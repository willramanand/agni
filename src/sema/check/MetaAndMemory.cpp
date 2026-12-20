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

namespace Agni {

// D584 / D659: whether a value of `t` owns a Linear value: a `<linear T>` parameter, or an
// aggregate (array, optional, result, `own`, struct field, enum payload) holding one, or
// an instance whose `<linear T>` argument holds one (D869). Pointers and references never
// own their referent. `seen` stops recursive instances.
bool Checker::holds_linear(const Type& t,
                  std::optional<std::unordered_set<std::string_view>>& seen) const {
    if (t.Pointer() || t.Reference() || t.SignatureLeaf()) {
        return false;
    }
    if (t.ContainsLinear()) {
        return true; // DF.4a: a `linear struct` value (or one holding it)
    }
    if (t.m_Form == Type::Form::Parameter) {
        if (const auto* active_params = ActiveTypeParameters(program)) {
            for (const auto& parameter : *active_params) {
                if (parameter.m_LinearBound && parameter.m_Type == t) {
                    return true;
                }
            }
        }
        return false;
    }
    if ((t.m_Element && holds_linear(*t.m_Element, seen)) ||
        (t.m_Error && holds_linear(*t.m_Error, seen))) {
        return true;
    }
    // D589: Uninit<Linear> is not Linear (the obligation returns at assume_init).
    if (t.m_Form != Type::Form::Named || !t.m_Traits || !t.m_Traits->m_Parametric || t.m_Traits->m_NeverDrops) {
        return false;
    }
    if (!seen) {
        seen.emplace();
    }
    if (!seen->insert(t.m_Name.Str()).second) {
        return false;
    }
    if (auto structure = program.m_Structures->find(t.m_Name);
        structure != program.m_Structures->end()) {
        if (!structure->second->m_Closure && linear_argument(*structure->second, seen)) {
            return true;
        }
        for (const auto& field : structure->second->m_Fields) {
            if (holds_linear(field.m_Type, seen)) {
                return true;
            }
        }
    }
    if (auto enumeration = program.m_Enumerations->find(t.m_Name);
        enumeration != program.m_Enumerations->end()) {
        if (linear_argument(*enumeration->second, seen)) {
            return true;
        }
        for (const auto& variant : enumeration->second->m_Variants) {
            for (const auto& field : variant.m_Fields) {
                if (holds_linear(field.m_Type, seen)) {
                    return true;
                }
            }
        }
    }
    return false;
}
std::optional<lowering::IrType> Checker::layout_type(const Type& t, std::set<std::string>& open) {
    return CheckedIrShape(layout_types, program, t, open);
}
// H9.2b (D-C69): E0872 unless `t` is a table type (symbol_table_shape); `call` names
// the call in the message.
void Checker::link_table_check(const Type& t, Span span, const std::string& call) {
    std::string why;
    if (!symbol_table_shape(program, t, why)) {
        fail_nonthrowing(s, "E0872", why + " ('" + call + "')", span);
        return;
    }
}
// L-7 slice 1: E0102 unless `t` is a reflect struct (reflect_descriptor).
void Checker::reflect_check(const Type& t, Span span) {
    std::string why;
    if (!ReflectDescriptor(program, t, why)) {
        fail_nonthrowing(s, "E0102", why, span);
        return;
    }
}
void Checker::validate_meta_annotation_type(const Type& ann, Span span) {
    if (TypeMentionsParameter(ann)) {
        return;
    }
    const auto found = ann.m_Form == Type::Form::Named ? program.m_Structures->find(ann.m_Name)
                                               : program.m_Structures->end();
    if (found == program.m_Structures->end() || found->second->m_MetaAnnotationTargets == 0) {
        fail_nonthrowing(s, "E0801",
                         "type " + display_type(ann) + " is not a `@meta::annotation` struct",
                         span);
        return;
    }
}
std::string Checker::meta_short_type_name(const Program& program, const Type& t) {
    if (t.m_Form == Type::Form::Named) {
        if (const auto st = program.m_Structures->find(t.m_Name); st != program.m_Structures->end()) {
            return st->second->m_Name;
        }
        if (const auto en = program.m_Enumerations->find(t.m_Name);
            en != program.m_Enumerations->end()) {
            return en->second->m_Name;
        }
    }
    return Agni::DisplayType(t);
}
void Checker::fold_meta_fn_query(E& e, bool has_only, const Function& target_fn, const Type& ann_type) {
    if (!TypeMentionsParameter(ann_type) && user_annotations_checked) {
        const UserAnnotation* hit = nullptr;
        for (const auto& ua : target_fn.m_UserAnnotations) {
            if (ua.m_ResolvedStruct == ann_type.m_Name.Str()) {
                hit = &ua;
                break;
            }
        }
        if (has_only) {
            const bool found_ann = hit != nullptr;
            e->m_Kind = Expr::Kind::Boolean;
            e->m_Text = found_ann ? "true" : "false";
            e->m_Constant = Wide{found_ann ? 1 : 0};
            e->m_Type = Type{"bool"};
            e->m_Args.clear();
            e->m_TypeArgs.reset();
            e->m_IsPlace = false;
            return;
        }
        const Type opt_type = Type::Compose(Type::Form::Optional, ann_type);
        e->m_Args.clear();
        e->m_TypeArgs.reset();
        e->m_IsPlace = false;
        if (hit && hit->m_Evaluated) {
            e->m_Kind = Expr::Kind::Present;
            e->m_Type = opt_type;
            e->m_Args.push_back(clone_constant(*hit->m_Evaluated, e->m_Span));
        } else {
            e->m_Kind = Expr::Kind::Null;
            e->m_Type = opt_type;
        }
        return;
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Text = has_only ? "meta_fn_has_annotation" : "meta_fn_annotation";
    e->m_Type = has_only ? Type{"bool"} : Type::Compose(Type::Form::Optional, ann_type);
    e->m_CastType = ann_type;
    e->m_LinkName = target_fn.m_LinkName;
    e->m_Args.clear();
    e->m_TypeArgs.reset();
    e->m_IsPlace = false;
}
void Checker::fold_meta_type_query(E& e, const std::string& method, const Type& target,
                          const Type* ann_type) {
    if (method == "Type.name") {
        const Type sv_type = StringViewType(program, s, e->m_Span);
        if (aborted()) {
            return;
        }
        e->m_Kind = Expr::Kind::Integer;
        e->m_Literal = Expr::Literal::Text;
        e->m_Text = meta_short_type_name(program, target);
        e->m_Type = sv_type;
        e->m_Args.clear();
        e->m_InstanceCall.reset();
        e->m_TypeArgs.reset();
        e->m_IsPlace = false;
        return;
    }
    const std::vector<UserAnnotation>* list = nullptr;
    if (target.m_Form == Type::Form::Named) {
        if (const auto st = program.m_Structures->find(target.m_Name);
            st != program.m_Structures->end()) {
            list = &st->second->m_UserAnnotations;
        } else if (const auto en = program.m_Enumerations->find(target.m_Name);
                   en != program.m_Enumerations->end()) {
            list = &en->second->m_UserAnnotations;
        }
    }
    const UserAnnotation* hit = nullptr;
    if (list && ann_type) {
        for (const auto& ua : *list) {
            if (ua.m_ResolvedStruct == ann_type->m_Name.Str()) {
                hit = &ua;
                break;
            }
        }
    }
    if (method == "Type.has") {
        const bool found_ann = hit != nullptr;
        e->m_Kind = Expr::Kind::Boolean;
        e->m_Text = found_ann ? "true" : "false";
        e->m_Constant = Wide{found_ann ? 1 : 0};
        e->m_Type = Type{"bool"};
        e->m_Args.clear();
        e->m_InstanceCall.reset();
        e->m_TypeArgs.reset();
        e->m_IsPlace = false;
        return;
    }
    if (!ann_type) { // only `Type.name` passes none, and it returned above
        return;
    }
    const Type opt_type = Type::Compose(Type::Form::Optional, *ann_type);
    e->m_Args.clear();
    e->m_InstanceCall.reset();
    e->m_TypeArgs.reset();
    e->m_IsPlace = false;
    if (hit && hit->m_Evaluated) {
        e->m_Kind = Expr::Kind::Present;
        e->m_Type = opt_type;
        e->m_Args.push_back(clone_constant(*hit->m_Evaluated, e->m_Span));
    } else {
        e->m_Kind = Expr::Kind::Null;
        e->m_Type = opt_type;
    }
}
// std::reflect's builtins: `reflect_descriptor<T>(): StringView` (T's descriptor text) and
// `reflect_kind<V>(): u32` (V's FieldKind code). PointerMethod lowering answers per
// instance (cast_type = T, a parameter in a generic body); a concrete T is checked here.
void Checker::reflect_builtin(E& e, const std::string& name) {
    if (name == "fn_annotation") {
        if (const auto* code = BuiltinArgumentError(*e, 1, 1)) {
            fail_nonthrowing(
                s, code,
                "reflect::fn_annotation<A>(f) takes one type argument and one function path",
                e->m_Span);
            return;
        }
        const Type ann_type = ResolveLocalType(program, unit, scopes, (*e->m_TypeArgs)[0].m_Type, (*e->m_TypeArgs)[0].m_Span);
        if (aborted()) {
            return;
        }
        validate_meta_annotation_type(ann_type, e->m_Span);
        if (aborted()) {
            return;
        }
        const auto& arg = e->m_Args[0];
        Function* target_fn = nullptr;
        if (arg && arg->m_Kind == Expr::Kind::Name && !scopes.HasLocalRoot(arg->m_Text)) {
            target_fn = find_function(arg->m_Text, arg->m_Span);
            if (aborted()) {
                return;
            }
        }
        if (!target_fn) {
            fail_nonthrowing(
                s, "E0805",
                "`reflect::fn_annotation<A>(f)` requires a function path, not a runtime value",
                arg ? arg->m_Span : e->m_Span);
            return;
        }
        fold_meta_fn_query(e, false, *target_fn, ann_type);
        return;
    }
    if (name == "reflect_type_annotation" || name == "reflect_field_annotation" ||
        name == "reflect_variant_annotation") {
        const bool takes_index = name != "reflect_type_annotation";
        if (const auto* code = BuiltinArgumentError(*e, 2, takes_index ? 1 : 0)) {
            fail_nonthrowing(s, code, name + "<T, A> takes two type arguments", e->m_Span);
            return;
        }
        const Type t = ResolveLocalType(program, unit, scopes, (*e->m_TypeArgs)[0].m_Type, (*e->m_TypeArgs)[0].m_Span);
        if (aborted()) {
            return;
        }
        const Type ann = ResolveLocalType(program, unit, scopes, (*e->m_TypeArgs)[1].m_Type, (*e->m_TypeArgs)[1].m_Span);
        if (aborted()) {
            return;
        }
        validate_meta_annotation_type(ann, e->m_Span);
        if (aborted()) {
            return;
        }
        if (!TypeMentionsParameter(t)) {
            if (name == "reflect_field_annotation") {
                reflect_check(t, e->m_Span);
                if (aborted()) {
                    return;
                }
            } else if (name == "reflect_variant_annotation" && !is_meta_enum(program, t)) {
                fail_nonthrowing(s, "E0102",
                                 "type " + display_type(t) + " is not an enum (expected an `enum`)",
                                 e->m_Span);
                return;
            }
        }
        if (takes_index) {
            expression(e->m_Args[0], Type{"usize"});
            if (aborted()) {
                return;
            }
        }
        e->m_Kind = Expr::Kind::PointerMethod;
        e->m_Text = name;
        e->m_Type = Type::Compose(Type::Form::Optional, ann);
        e->m_CastType = t;
        e->m_TypeArgs.reset();
        e->m_IsPlace = false;
        return;
    }
    if (const auto* code = BuiltinArgumentError(*e, 1, 0)) {
        fail_nonthrowing(s, code, name + "<T>() takes one type argument", e->m_Span);
        return;
    }
    const Type t = ResolveLocalType(program, unit, scopes, (*e->m_TypeArgs)[0].m_Type, (*e->m_TypeArgs)[0].m_Span);
    if (aborted()) {
        return;
    }
    if (name == "reflect_descriptor" && t.m_Form != Type::Form::Parameter) {
        reflect_check(t, e->m_Span);
        if (aborted()) {
            return;
        }
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Text = name;
    if (name == "type_id" || name == "layout_id") {
        const auto id = name == "layout_id" ? LangItem::LayoutId : LangItem::TypeId;
        e->m_Type = LangItemType(program, id, s, e->m_Span);
    } else {
        e->m_Type = name == "reflect_kind" ? Type{"u32"} : StringViewType(program, s, e->m_Span);
    }
    if (aborted()) {
        return;
    }
    e->m_CastType = t;
    e->m_TypeArgs.reset();
    e->m_IsPlace = false;
}
// UA.2 / UA.6: std::meta free builtins.
std::optional<std::string> Checker::meta_builtin_name(const std::string& text) const {
    if (scopes.HasLocalRoot(text)) {
        return std::nullopt;
    }
    const auto selected = FindModuleMember(program, unit, text);
    if (!selected) {
        return std::nullopt;
    }
    if (program.BuiltinFamily(*selected->first, selected->second) != BuiltinFamily::Meta) {
        return std::nullopt;
    }
    if (selected->second == "fields" || selected->second == "variants" ||
        selected->second == "methods" || selected->second == "has_hidden" ||
        selected->second == "of" || selected->second == "annotation" ||
        selected->second == "has_annotation") {
        return selected->second;
    }
    return std::nullopt;
}
bool Checker::meta_builtin(E& e) {
    const auto found = meta_builtin_name(e->m_Text);
    if (!found) {
        return false;
    }
    if (*found == "fields") {
        fail_nonthrowing(
            s, "E0805",
            "'meta::fields<T>()' can only appear as the iterable of a `const for` statement",
            e->m_Span);
        return true;
    }
    if (*found == "variants") {
        fail_nonthrowing(
            s, "E0805",
            "'meta::variants<E>()' can only appear as the iterable of a `const for` statement",
            e->m_Span);
        return true;
    }
    if (*found == "methods") {
        fail_nonthrowing(
            s, "E0805",
            "'meta::methods<T>()' can only appear as the iterable of a `const for` statement",
            e->m_Span);
        return true;
    }
    if (*found == "of") {
        if (const auto* code = BuiltinArgumentError(*e, 1, 0)) {
            fail_nonthrowing(s, code, "meta::of<T>() takes one type argument and no arguments",
                             e->m_Span);
            return true;
        }
        const Type t = ResolveLocalType(program, unit, scopes, (*e->m_TypeArgs)[0].m_Type, (*e->m_TypeArgs)[0].m_Span);
        if (aborted()) {
            return true;
        }
        const auto* type_template = RequireLangStruct(program, LangItem::Type, s, e->m_Span);
        if (aborted() || !type_template) {
            return true;
        }
        const Type type_inst =
            InstantiateType(program, type_template, nullptr, {t}, &unit, e->m_Span);
        if (aborted()) {
            return true;
        }
        auto zero = make_expr();
        zero->m_Kind = Expr::Kind::Integer;
        zero->m_Literal = Expr::Literal::Number;
        zero->m_Text = "0";
        zero->m_Constant = Wide{0};
        zero->m_Type = Type{"u8"};
        zero->m_Span = e->m_Span;
        e->m_Kind = Expr::Kind::Initializer;
        e->m_Text = type_inst.m_Name.Str();
        e->m_Type = type_inst;
        e->m_Args.clear();
        e->m_FieldNames = {"_sealed"};
        e->m_FieldIndices = {0};
        e->m_Args.push_back(std::move(zero));
        e->m_TypeArgs.reset();
        e->m_IsPlace = false;
        return true;
    }
    if (*found == "annotation" || *found == "has_annotation") {
        const bool has_only = *found == "has_annotation";
        if (const auto* code = BuiltinArgumentError(*e, 1, 1)) {
            fail_nonthrowing(
                s, code,
                "meta::" + *found + "<A>(f) takes one type argument and one function path",
                e->m_Span);
            return true;
        }
        const Type ann_type = ResolveLocalType(program, unit, scopes, (*e->m_TypeArgs)[0].m_Type, (*e->m_TypeArgs)[0].m_Span);
        if (aborted()) {
            return true;
        }
        validate_meta_annotation_type(ann_type, e->m_Span);
        if (aborted()) {
            return true;
        }
        const auto& arg = e->m_Args[0];
        Function* target_fn = nullptr;
        if (arg && arg->m_Kind == Expr::Kind::Name && !scopes.HasLocalRoot(arg->m_Text)) {
            target_fn = find_function(arg->m_Text, arg->m_Span);
            if (aborted()) {
                return true;
            }
        }
        if (!target_fn) {
            fail_nonthrowing(
                s, "E0805",
                "`meta::" + *found + "<A>(f)` requires a function path, not a runtime value",
                arg ? arg->m_Span : e->m_Span);
            return true;
        }
        fold_meta_fn_query(e, has_only, *target_fn, ann_type);
        return true;
    }
    if (const auto* code = BuiltinArgumentError(*e, 1, 0)) {
        fail_nonthrowing(s, code, "meta::has_hidden<T>() takes one type argument and no arguments",
                         e->m_Span);
        return true;
    }
    const Type t = ResolveLocalType(program, unit, scopes, (*e->m_TypeArgs)[0].m_Type, (*e->m_TypeArgs)[0].m_Span);
    if (aborted()) {
        return true;
    }
    if (!is_meta_record(program, t) && !is_self_record_ok(t)) {
        fail_nonthrowing(
            s, "E0102",
            "type " + display_type(t) +
                " does not implement meta::Record (expected a `struct` or `c struct`)",
            e->m_Span);
        return true;
    }
    if (!TypeMentionsParameter(t)) {
        const bool hidden = meta_has_hidden(program, t, module.m_Name);
        e->m_Kind = Expr::Kind::Boolean;
        e->m_Text = hidden ? "true" : "false";
        e->m_Constant = Wide{hidden ? 1 : 0};
        e->m_Type = Type{"bool"};
        e->m_Args.clear();
        e->m_TypeArgs.reset();
        e->m_IsPlace = false;
        return true;
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Text = "meta_has_hidden";
    e->m_Type = Type{"bool"};
    e->m_CastType = t;
    e->m_Args.clear();
    e->m_TypeArgs.reset();
    e->m_IsPlace = false;
    return true;
}
// `memory::size_of<T>()` / `memory::align_of<T>()` (spec section 13 Static assertions and
// layout queries): a usize constant when `T` is laid out here, else (a generic `T`) the
// PointerMethod lowering answers per instance (cast_type = T). No unsafe needed.
void Checker::layout_query(E& e, const std::string& name) {
    const std::string spelled = "memory::" + name;
    if (!e->m_Args.empty()) {
        fail_nonthrowing(s, "E0127", spelled + "<T>() takes no arguments", e->m_Span);
        return;
    }
    if (const auto* code = BuiltinArgumentError(*e, 1)) {
        fail_nonthrowing(s, code, spelled + " takes one type argument: " + spelled + "<T>()",
                         e->m_Span);
        return;
    }
    const Type t = ResolveLocalType(program, unit, scopes, (*e->m_TypeArgs)[0].m_Type, (*e->m_TypeArgs)[0].m_Span);
    if (aborted()) {
        return;
    }
    if (t == Type{"void"} || (t.m_Form == Type::Form::Array && t.m_Length == Type::k_Unsized)) {
        fail_nonthrowing(s, "E0102",
                         spelled + " needs a sized type; `" + display_type(t) + "` has no size",
                         e->m_Span);
        return;
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Text = name;
    e->m_Type = Type{"usize"};
    e->m_CastType = t;
    e->m_TypeArgs.reset();
    e->m_IsPlace = false;
    e->m_LayoutQuery = true;
    std::set<std::string> open;
    if (auto laid = layout_type(t, open)) {
        if (aborted()) {
            return;
        }
        e->m_Constant = Wide(name == "size_of" ? layout_types.alloc_size(*laid)
                                             : layout_types.alignment(*laid));
    }
}
// c-static-assert-ed4: each `.f` of a checked offset_of path links to its field
// declaration (go-to-def / hover / references), like `x.f` (EditorLinks::IndexMember); OffsetPath
// already proved every step a visible struct field.
void Checker::index_offset_path(const Expr& path, Type at) {
    if (!program.m_Resolutions) {
        return;
    }
    std::vector<const Expr*> steps;
    for (const Expr* step = &path; step;
         step = step->m_Kind == Expr::Kind::Member ? step->m_Args[0].Get() : nullptr) {
        steps.push_back(step);
    }
    std::reverse(steps.begin(), steps.end());
    for (const Expr* step : steps) {
        const auto found = program.m_Structures->find(at.m_Name);
        if (at.m_Form != Type::Form::Named || found == program.m_Structures->end()) {
            return;
        }
        const auto& structure = *found->second;
        const auto name = step->m_Kind == Expr::Kind::Member ? step->m_Text : step->m_Text.substr(1);
        const auto field = std::find_if(structure.m_Fields.begin(), structure.m_Fields.end(),
                                        [&](const Field& f) { return f.m_Name == name; });
        if (field == structure.m_Fields.end()) {
            return;
        }
        const auto use = MemberAfter(
            s.m_Text, step->m_Kind == Expr::Kind::Member ? step->m_Args[0]->m_Span.m_End : step->m_Span.m_Start);
        if (const auto* owner = FindUnitByModule(program, structure.m_ModuleName)) {
            IndexLink(program, s, use, Describe(*owner, structure, *field));
        }
        at = field->m_Type;
    }
}
// `memory::offset_of<T>(.field.path)`: a usize constant (OffsetPath, D669).
void Checker::offset_query(E& e) {
    if (const auto* code = BuiltinArgumentError(*e, 1)) {
        fail_nonthrowing(s, code,
                         "memory::offset_of takes one type argument: memory::offset_of<T>(.f)",
                         e->m_Span);
        return;
    }
    if (e->m_Args.size() != 1) {
        fail_nonthrowing(s, "E0834", "memory::offset_of<T>(.field.path) takes one field path",
                         e->m_Span);
        return;
    }
    const Type root = ResolveLocalType(program, unit, scopes, (*e->m_TypeArgs)[0].m_Type, (*e->m_TypeArgs)[0].m_Span);
    if (aborted()) {
        return;
    }
    const uint64_t offset = OffsetPath(program, unit, root, *e);
    if (aborted()) {
        return;
    }
    index_offset_path(*e->m_Args[0], root);
    e->m_Kind = Expr::Kind::Integer;
    e->m_Literal = Expr::Literal::Number;
    e->m_Text = std::to_string(offset);
    e->m_Type = Type{"usize"};
    e->m_Constant = Wide(offset);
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
void Checker::assertion(E& e) {
    const bool wrong_count = e->m_Args.empty() || e->m_Args.size() > 2;
    if (wrong_count || (e->m_Args.size() == 2 && (e->m_Args[1]->m_Literal != Expr::Literal::Text ||
                                                e->m_Args[1]->m_Kind != Expr::Kind::Integer))) {
        fail_nonthrowing(s, wrong_count ? "E0127" : "E0102",
                         "assert takes a condition and an optional string literal message",
                         e->m_Span);
        return;
    }
    expression(e->m_Args[0], Type{"bool"});
    if (aborted()) {
        return;
    }
    const auto& span = e->m_Args[0]->m_Span;
    std::string condition = s.m_Text.substr(span.m_Start, span.m_End - span.m_Start);
    for (auto& c : condition) {
        c = c == '\n' || c == '\r' || c == '\t' ? ' ' : c;
    }
    std::string text = "P0009: assertion failed: ";
    text += e->m_Args.size() == 2 ? e->m_Args[1]->m_Text + " (" + condition + ")" : condition;
    e->m_Args.resize(1);
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Text = "assert";
    e->m_LinkName = text;
    e->m_Type = Type{"void"};
    e->m_IsPlace = false;
}
// RF2.d.6 (D1099): whether `e` reads a field / element of a literal aggregate (a composite
// constant's copied tree: `P.x`, `ARR[1]`).
bool Checker::reads_literal_part(const Expr& e) {
    if (e.m_Kind == Expr::Kind::Variant || (e.m_Kind == Expr::Kind::PointerMethod &&
                                    (e.m_Text == "distinct_repr" || e.m_Text == "enum_from_raw"))) {
        return true;
    }
    if ((e.m_Kind == Expr::Kind::Member || e.m_Kind == Expr::Kind::Index) && !e.m_Args.empty() && e.m_Args[0]) {
        const Expr* base = e.m_Args[0].Get();
        // Rvalue field and array access materialize the copied literal in a temporary.
        while ((base->m_Kind == Expr::Kind::Member || base->m_Kind == Expr::Kind::Index ||
                base->m_Kind == Expr::Kind::Temporary) &&
               !base->m_Args.empty() && base->m_Args[0]) {
            base = base->m_Args[0].Get();
        }
        if (base->m_Kind == Expr::Kind::Initializer || base->m_Kind == Expr::Kind::ArrayLiteral ||
            base->m_Kind == Expr::Kind::ArrayRepeat) {
            return true;
        }
    }
    return std::any_of(e.m_Args.begin(), e.m_Args.end(),
                       [](const E& arg) { return arg && reads_literal_part(*arg); });
}
// UA2 / P1: `e` asks `meta::has_hidden`, a `meta::Type` query, or a generic `const fn`
// call about a type that mentions a type parameter, so it folds only per instance. A bare
// generic layout query (`size_of<T>` etc.) stays E0835 (test_static_assert pins it).
bool Checker::asks_generic_query(const Expr& e) const {
    if (e.m_Kind == Expr::Kind::PointerMethod && e.m_Text == "meta_has_hidden" &&
        TypeMentionsParameter(e.m_CastType)) {
        return true;
    }
    if (e.m_Kind == Expr::Kind::Call && e.m_InstanceCall && e.m_InstanceCall->m_Generic) {
        const Function* g = e.m_InstanceCall->m_Generic;
        const bool meta_type_query = g->m_Builtin &&
                                     program.BuiltinFamily(*g) == BuiltinFamily::Meta &&
                                     g->m_Name.starts_with("Type.");
        const bool parametric_arg =
            std::ranges::any_of(e.m_InstanceCall->m_Args,
                                [](const Type& t) { return TypeMentionsParameter(t); }) ||
            (!e.m_Args.empty() && e.m_Args[0] && TypeMentionsParameter(e.m_Args[0]->m_Type));
        if (meta_type_query && parametric_arg) {
            return true;
        }
        if (const_callee(e, true) != nullptr &&
            std::ranges::any_of(e.m_InstanceCall->m_Args,
                                [](const Type& t) { return TypeMentionsParameter(t); })) {
            return true;
        }
    }
    return std::any_of(e.m_Args.begin(), e.m_Args.end(),
                       [this](const auto& a) { return a && asks_generic_query(*a); });
}
void Checker::static_assertion(E& e, bool keep_operands) {
    const bool wrong_count = e->m_Args.size() != 2;
    if (wrong_count || e->m_Args[1]->m_Literal != Expr::Literal::Text ||
        e->m_Args[1]->m_Kind != Expr::Kind::Integer) {
        fail_nonthrowing(s, wrong_count ? "E0127" : "E0102",
                         "static_assert takes a condition and a string literal message", e->m_Span);
        return;
    }
    expression(e->m_Args[0], Type{"bool"});
    if (aborted()) {
        return;
    }
    const std::string& message = e->m_Args[1]->m_Text;
    const bool defer_generic =
        keep_operands && current_function && asks_generic_query(*e->m_Args[0]);
    if (!defer_generic) {
        run_const_calls(e->m_Args[0], "static_assert"); // L-7 slice 3: const fn calls
        if (aborted()) {
            return;
        }
        if (!e->m_Args[0]->m_Constant && reads_literal_part(*e->m_Args[0])) {
            // RF2.d.6 (D1099): a field / element of a composite constant (`P.x == 1`, its use a
            // copied literal tree) folds through the interpreter; anything else stays E0835.
            const auto hooks = const_generics();
            const auto outcome = const_eval::expression(
                *e->m_Args[0], [&](const Expr& call) { return const_callee(call, false); },
                &hooks);
            if (outcome.error.empty() && outcome.value) {
                e->m_Args[0]->m_Constant = *outcome.value;
            }
        }
    }
    if (!e->m_Args[0]->m_Constant && defer_generic) {
        // UA2: the condition holds per instance (`!meta::has_hidden<Self>()` in a default
        // interface body); the program pass checks it at each conformance / concrete call.
        fn_static_assert_reqs.push_back(
            {current_function, e->m_Args[0].Get(), message, module.m_Name});
        e->m_Kind = Expr::Kind::Boolean;
        e->m_Text = "true";
        // The instantiator re-checks it in every instance it clones (codegen/instances.cpp),
        // which also covers instances this pass cannot see (a generic conformance's target,
        // a generic caller forwarding its parameter).
        e->m_LinkName = std::string(deferred_static_assert_mark);
        e->m_Type = Type{"bool"};
        e->m_Constant = Wide(1);
        e->m_IsPlace = false;
        return;
    }
    if (!e->m_Args[0]->m_Constant) {
        fail_nonthrowing(s, "E0835", "static_assert condition is not a constant: " + message,
                         e->m_Args[0]->m_Span);
        return;
    }
    if (*e->m_Args[0]->m_Constant == 0) {
        fail_nonthrowing(s, "E0835", "static_assert failed: " + message, e->m_Args[0]->m_Span);
        return;
    }
    e->m_Kind = Expr::Kind::Boolean;
    e->m_Text = "true";
    if (!keep_operands) {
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
bool Checker::byte_operation_name(std::string_view name) {
    static constexpr std::array<std::string_view, 7> names{
        "bitcast", "transmute", "bytes_of", "bytes_of_mut", "zeroed", "c_zeroed", "read_from"};
    return std::find(names.begin(), names.end(), name) != names.end();
}
void Checker::byte_operation(E& e, const std::string& name) {
    const std::string spelled = "memory::" + name;
    const bool cast = name == "bitcast" || name == "transmute";
    const bool view = name == "bytes_of" || name == "bytes_of_mut";
    if (name == "transmute" && unsafe_depth == 0) {
        record_stop(
            s,
            diagnostic_rules::error(
                s, diagnostic_rules::missing_unsafe, e->m_Span,
                "'memory::transmute' requires an `unsafe { }` block (the bytes must be a "
                "valid value of the target type); use memory::bitcast for Plain types",
                "unsafe-operation",
                "Verify the operation's safety requirements before introducing an unsafe block."));
        return;
    }
    const size_t want = name == "zeroed" || name == "c_zeroed" ? 0
                        : name == "read_from"                  ? 2
                                                               : 1;
    if (e->m_Args.size() != want) {
        fail_nonthrowing(s, "E0127",
                         spelled + " takes " +
                             (want == 0   ? std::string("no arguments")
                              : want == 1 ? std::string("one argument")
                                          : std::string("two arguments: (bytes, offset)")),
                         e->m_Span);
        return;
    }
    std::optional<Type> target;
    if (e->m_TypeArgs) {
        if (const auto* code = BuiltinArgumentError(*e, 1)) {
            fail_nonthrowing(s, code, spelled + " takes one type argument", e->m_Span);
            return;
        }
        target = ResolveLocalType(program, unit, scopes, (*e->m_TypeArgs)[0].m_Type, (*e->m_TypeArgs)[0].m_Span);
        if (aborted()) {
            return;
        }
    } else if (!view) {
        fail_nonthrowing(s, "E0127",
                         spelled + " needs its type argument: " + spelled + "<T>(..)", e->m_Span);
        return;
    }
    const auto not_plain = [&](const Type& t, Span span) {
        fail_nonthrowing(
            s, "E0832",
            spelled +
                " needs a Plain type (every bit pattern valid: integers, floats, "
                "arrays and padding-free structs of them); `" +
                display_type(t) + "` is not Plain" + PlainFailureTail(program, t),
            span);
    };
    const auto sized = [&](const Type& t) -> std::optional<uint64_t> {
        std::set<std::string> open;
        if (auto laid = layout_type(t, open)) {
            return layout_types.alloc_size(*laid);
        }
        return std::nullopt;
    };
    Type produced{"void"};
    if (cast) {
        if (!target || *target == Type{"void"}) {
            fail_nonthrowing(s, "E0102", spelled + " needs a sized target type", e->m_Span);
            return;
        }
        expression(e->m_Args[0]);
        if (aborted()) {
            return;
        }
        const Type& from = e->m_Args[0]->m_Type;
        if (name == "bitcast") {
            if (!PlainType(program, from)) {
                not_plain(from, e->m_Args[0]->m_Span);
                return;
            }
            if (!PlainType(program, *target)) {
                not_plain(*target, e->m_Span);
                return;
            }
        }
        const auto a = sized(from);
        if (aborted()) {
            return;
        }
        const auto b = sized(*target);
        if (aborted()) {
            return;
        }
        // RF1.d (D1027): a side naming a type parameter is sized per instance
        // (byte_cast_instance_error, run by the generic clone pass).
        const bool generic_side =
            (!a && TypeMentionsParameter(from)) || (!b && TypeMentionsParameter(*target));
        if (generic_side) {
            produced = *target;
        } else if (!a || !b || *a != *b) {
            fail_nonthrowing(
                s, "E0831",
                spelled + " needs equal sizes: `" + display_type(from) + "` is " +
                    (a ? std::to_string(*a) + " bytes" : std::string("not sized here")) + ", `" +
                    display_type(*target) + "` is " +
                    (b ? std::to_string(*b) + " bytes" : std::string("not sized here")),
                e->m_Span);
            return;
        }
        produced = *target;
    } else if (view) {
        const bool mut = name == "bytes_of_mut";
        expression(e->m_Args[0]);
        if (aborted()) {
            return;
        }
        const Type& reference = e->m_Args[0]->m_Type;
        if (mut ? reference.m_Form != Type::Form::MutableReference : !reference.Reference()) {
            fail_nonthrowing(
                s, "E0102",
                spelled + " takes " + (mut ? "a `&mut` reference" : "a reference") + ": " +
                    spelled + (mut ? "(&mut v)" : "(&v)"),
                e->m_Args[0]->m_Span);
            return;
        }
        const Type& pointee = *reference.m_Element;
        if (target && *target != pointee) {
            fail_nonthrowing(
                s, "E0102",
                spelled + "<" + display_type(*target) + "> takes a reference to `" +
                    display_type(*target) + "`",
                e->m_Args[0]->m_Span);
            return;
        }
        if (!PlainType(program, pointee)) {
            not_plain(pointee, e->m_Args[0]->m_Span);
            return;
        }
        target = pointee;
        produced = Type::Compose(mut ? Type::Form::MutableReference : Type::Form::SharedReference,
                                 Type::Array(Type{"u8"}, Type::k_Unsized));
    } else if (name == "c_zeroed") {
        std::set<std::string> open;
        if (const auto why = ZeroValidFailure(program, *target, open); !why.empty()) {
            fail_nonthrowing(
                s, "E0832",
                spelled +
                    " needs a type whose all-zero bytes are a valid value (numbers, "
                    "nullable pointers, c enums, records and arrays of them; padding "
                    "is fine); `" +
                    display_type(*target) + "` is not: " + why,
                e->m_Span);
            return;
        }
        produced = *target;
    } else {
        if (!PlainType(program, *target)) {
            not_plain(*target, e->m_Span);
            return;
        }
        if (name == "read_from") {
            expression(e->m_Args[0], Type::Compose(Type::Form::SharedReference,
                                                 Type::Array(Type{"u8"}, Type::k_Unsized)));
            if (aborted()) {
                return;
            }
            expression(e->m_Args[1], Type{"usize"});
            if (aborted()) {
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
bool Checker::memory_intrinsic_declared(const Module& owner, const std::string& name) const {
    const auto family = program.BuiltinFamily(owner, name);
    return family == BuiltinFamily::Memory || family == BuiltinFamily::Arch ||
           family == BuiltinFamily::Hint || family == BuiltinFamily::Reflect;
}
std::optional<std::string> Checker::memory_intrinsic_name(const std::string& text) {
    // H2.3c: `uninit_value<T>()` = a T with no store (Uninit.new's body); std::memory only.
    // GE.1b: std::memory's own bodies name its operations unqualified (`forget(..)`).
    if (text.find('.') == std::string::npos && memory_intrinsic_declared(module, text)) {
        return text;
    }
    // An import binds by the declaration it names (`import std::memory::size_of;`), exactly
    // like the qualified spelling; a local of that name shadows it.
    if (scopes.HasLocalRoot(text)) {
        return std::nullopt;
    }
    auto selected = FindModuleMember(program, unit, text);
    if (!selected && (text == "size_of" || text == "align_of" || text == "offset_of") &&
        !ModuleShadowsName(unit, text)) {
        selected = FindModuleMember(program, unit, "$" + text);
    }
    if (!selected || !memory_intrinsic_declared(*selected->first, selected->second)) {
        return std::nullopt;
    }
    return selected->second;
}
// R5.1b (history.md#r5-alloc-collections): the raw allocation trio. `alloc(size, align): u8*?`
// is safe (None on failure); `free(p, size, align)` / `realloc(p, old, align,
// new): u8*?` are unsafe (p must come from this trio with the same size + align). A
// constant align that is not a power of two is E0844; a runtime one panics P0010.
void Checker::raw_allocation(E& e, const std::string& name) {
    const std::string spelled = "memory::" + name;
    if (name != "alloc" && unsafe_depth == 0) {
        record_stop(
            s,
            diagnostic_rules::error(
                s, diagnostic_rules::missing_unsafe, e->m_Span,
                "'" + spelled +
                    "' requires an `unsafe { }` block (the pointer must come from "
                    "memory::alloc / realloc with the same size and align)",
                "unsafe-operation",
                "Verify the operation's safety requirements before introducing an unsafe block."));
        return;
    }
    if (e->m_TypeArgs) {
        fail_nonthrowing(s, "E0127", spelled + " takes no type arguments", e->m_Span);
        return;
    }
    const size_t want = name == "alloc" ? 2 : name == "free" ? 3 : 4;
    if (e->m_Args.size() != want) {
        fail_nonthrowing(s, "E0127", spelled + " takes " + std::to_string(want) + " arguments",
                         e->m_Span);
        return;
    }
    const auto byte_pointer = Type::Compose(Type::Form::Pointer, Type{"u8"});
    size_t align_at = 1;
    if (name != "alloc") {
        expression(e->m_Args[0], byte_pointer);
        if (aborted()) {
            return;
        }
        align_at = 2;
    }
    for (size_t i = name == "alloc" ? 0 : 1; i < want; ++i) {
        expression(e->m_Args[i], Type{"usize"});
        if (aborted()) {
            return;
        }
    }
    if (const auto& align = e->m_Args[align_at]->m_Constant) {
        const Wide value = *align;
        if (value <= 0 || (value & (value - 1)) != 0) {
            fail_nonthrowing(s, "E0844",
                             spelled + " alignment must be a power of two (1, 2, 4, ..)",
                             e->m_Args[align_at]->m_Span);
            return;
        }
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Text = name;
    e->m_Type = name == "free" ? Type{"void"} : Type::Compose(Type::Form::Optional, byte_pointer);
    e->m_IsPlace = false;
}
bool Checker::memory_intrinsic(E& e, const std::optional<Type>& expected) {
    const auto found = memory_intrinsic_name(e->m_Text);
    if (!found) {
        return false;
    }
    const std::string& name = *found;
    if (name == "size_of" || name == "align_of") {
        layout_query(e, name);
        return true;
    }
    if (name == "offset_of") {
        offset_query(e);
        return true;
    }
    if (byte_operation_name(name)) {
        byte_operation(e, name);
        return true;
    }
    if (name == "has_feature") {
        has_feature_call(e);
        return true;
    }
    if (name == "reflect_descriptor" || name == "reflect_kind" || name == "type_id" ||
        name == "layout_id" || name == "type_name" || name == "reflect_type_annotation" ||
        name == "reflect_field_annotation" || name == "reflect_variant_annotation" ||
        name == "fn_annotation") {
        reflect_builtin(e, name);
        return true;
    }
    if (name == "uninit_value") {
        if (const auto* code = BuiltinArgumentError(*e, 1, 0)) {
            fail_nonthrowing(s, code, "uninit_value<T>() takes one type argument", e->m_Span);
            return true;
        }
        const Type t = ResolveLocalType(program, unit, scopes, (*e->m_TypeArgs)[0].m_Type, (*e->m_TypeArgs)[0].m_Span);
        if (aborted()) {
            return true;
        }
        e->m_Kind = Expr::Kind::PointerMethod;
        e->m_Type = t;
        e->m_CastType = e->m_Type;
        e->m_TypeArgs.reset();
        e->m_IsPlace = false;
        return true;
    }
    if (name == "black_box") {
        if (e->m_Args.size() != 1) {
            fail_nonthrowing(s, "E0127", "hint::black_box takes one argument", e->m_Span);
            return true;
        }
        std::optional<Type> explicit_type;
        if (e->m_TypeArgs) {
            if (const auto* code = BuiltinArgumentError(*e, 1)) {
                fail_nonthrowing(s, code, "hint::black_box takes at most one type argument",
                                 e->m_Span);
                return true;
            }
            explicit_type = ResolveLocalType(program, unit, scopes, (*e->m_TypeArgs)[0].m_Type, (*e->m_TypeArgs)[0].m_Span);
            if (aborted()) {
                return true;
            }
        }
        const auto inner_expected = explicit_type ? explicit_type : expected;
        expression(e->m_Args[0], inner_expected);
        if (aborted()) {
            return true;
        }
        const Type result_type = explicit_type ? *explicit_type : e->m_Args[0]->m_Type;
        if (result_type.m_Name == "void") {
            fail_nonthrowing(s, "E0102", "hint::black_box cannot take void", e->m_Span);
            return true;
        }
        e->m_Kind = Expr::Kind::PointerMethod;
        e->m_Text = "black_box";
        e->m_Type = result_type;
        e->m_CastType = result_type;
        e->m_TypeArgs.reset();
        e->m_IsPlace = false;
        return true;
    }
    if (name == "alloc" || name == "free" || name == "realloc") {
        raw_allocation(e, name);
        return true;
    }
    const bool maker = name == "with_exposed_provenance" || name == "without_provenance";
    const std::string spelled = "memory::" + name;
    if (name != "forget" && unsafe_depth == 0) {
        record_stop(
            s,
            diagnostic_rules::error(
                s, diagnostic_rules::missing_unsafe, e->m_Span,
                "'" + spelled + "' requires an `unsafe { }` block (" +
                    (maker ? "the address must belong to an exposed allocation or "
                             "non-Agni memory"
                           : "both ranges must be live and aligned for count elements") +
                    ")",
                "unsafe-operation",
                "Verify the operation's safety requirements before introducing an unsafe block."));
        return true;
    }
    const size_t want = maker || name == "forget" ? 1 : 3;
    if (e->m_Args.size() != want) {
        fail_nonthrowing(s, "E0127",
                         spelled + (want == 1 ? " takes one argument" : " takes three arguments"),
                         e->m_Span);
        return true;
    }
    std::optional<Type> element;
    if (e->m_TypeArgs) {
        if (const auto* code = BuiltinArgumentError(*e, 1)) {
            fail_nonthrowing(s, code, spelled + " takes one type argument", e->m_Span);
            return true;
        }
        element = ResolveLocalType(program, unit, scopes, (*e->m_TypeArgs)[0].m_Type, (*e->m_TypeArgs)[0].m_Span);
        if (aborted()) {
            return true;
        }
    } else if (maker) {
        fail_nonthrowing(s, "E0127",
                         spelled + " needs the pointee type: " + spelled + "<T>(address)",
                         e->m_Span);
        return true;
    }
    Type call_type{"void"};
    if (maker) {
        expression(e->m_Args[0], Type{"usize"});
        if (aborted()) {
            return true;
        }
        call_type = Type::Compose(Type::Form::Pointer, *element);
    } else if (name == "forget") {
        if (element) {
            expression(e->m_Args[0], *element);
        } else {
            expression(e->m_Args[0]);
        }
        if (aborted()) {
            return true;
        }
        // D584: a Linear value ends only through its consuming API, never a safe leak.
        // D659: checked on the value's whole type, so wrapping it does not hide it.
        std::optional<std::unordered_set<std::string_view>> seen;
        if (holds_linear(e->m_Args[0]->m_Type, seen)) {
            fail_nonthrowing(s, "E0102",
                             "memory::forget cannot end a Linear value (or one holding a Linear "
                             "value); use its consuming API",
                             e->m_Span);
            return true;
        }
        // D1092: only drop glue can release optional linear fields and
        // cancel opaque frames. A safe leak would skip it.
        if (e->m_Args[0]->m_Type.ContainsReleasedLinear()) {
            fail_nonthrowing(
                s, "E0102",
                "memory::forget cannot end a value whose cleanup may release a Linear "
                "value; let it drop",
                e->m_Span);
            return true;
        }
    } else {
        // copy(src: const T*, dst: T*, count) / set_bytes(dst: T*, value: u8, count).
        const bool fill = name == "set_bytes";
        if (element) {
            expression(e->m_Args[0],
                       Type::Compose(fill ? Type::Form::Pointer : Type::Form::ConstPointer, *element));
            if (aborted()) {
                return true;
            }
        } else {
            expression(e->m_Args[0]);
            if (aborted()) {
                return true;
            }
            if (!e->m_Args[0]->m_Type.Pointer()) {
                fail_nonthrowing(s, "E0102", spelled + " takes a pointer first", e->m_Args[0]->m_Span);
                return true;
            }
            element = *e->m_Args[0]->m_Type.m_Element;
        }
        if (fill && e->m_Args[0]->m_Type.m_Form != Type::Form::Pointer) {
            fail_nonthrowing(s, "E0102",
                             "memory::set_bytes writes; it needs a `T*`, not `const T*`",
                             e->m_Args[0]->m_Span);
            return true;
        }
        if (*element == Type{"void"}) {
            fail_nonthrowing(
                s, "E0102",
                spelled + " needs a sized pointee; cast `void*` with cast<u8>() first", e->m_Span);
            return true;
        }
        if (fill) {
            expression(e->m_Args[1], Type{"u8"});
        } else {
            expression(e->m_Args[1], Type::Compose(Type::Form::Pointer, *element));
        }
        if (aborted()) {
            return true;
        }
        expression(e->m_Args[2], Type{"usize"});
        if (aborted()) {
            return true;
        }
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Text = name;
    e->m_Type = call_type;
    e->m_TypeArgs.reset();
    e->m_IsPlace = false;
    return true;
}

}  // namespace Agni
