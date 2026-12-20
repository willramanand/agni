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
    if (t.pointer() || t.reference() || t.signature_leaf()) {
        return false;
    }
    if (t.contains_linear()) {
        return true; // DF.4a: a `linear struct` value (or one holding it)
    }
    if (t.form == Type::Parameter) {
        if (const auto* active_params = ActiveTypeParameters(program)) {
            for (const auto& parameter : *active_params) {
                if (parameter.linear_bound && parameter.type == t) {
                    return true;
                }
            }
        }
        return false;
    }
    if ((t.element && holds_linear(*t.element, seen)) ||
        (t.error && holds_linear(*t.error, seen))) {
        return true;
    }
    // D589: Uninit<Linear> is not Linear (the obligation returns at assume_init).
    if (t.form != Type::Named || !t.traits || !t.traits->parametric || t.traits->never_drops) {
        return false;
    }
    if (!seen) {
        seen.emplace();
    }
    if (!seen->insert(t.name.str()).second) {
        return false;
    }
    if (auto structure = program.structures->find(t.name);
        structure != program.structures->end()) {
        if (!structure->second->closure && linear_argument(*structure->second, seen)) {
            return true;
        }
        for (const auto& field : structure->second->fields) {
            if (holds_linear(field.type, seen)) {
                return true;
            }
        }
    }
    if (auto enumeration = program.enumerations->find(t.name);
        enumeration != program.enumerations->end()) {
        if (linear_argument(*enumeration->second, seen)) {
            return true;
        }
        for (const auto& variant : enumeration->second->variants) {
            for (const auto& field : variant.fields) {
                if (holds_linear(field.type, seen)) {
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
    const auto found = ann.form == Type::Named ? program.structures->find(ann.name)
                                               : program.structures->end();
    if (found == program.structures->end() || found->second->meta_annotation_targets == 0) {
        fail_nonthrowing(s, "E0801",
                         "type " + display_type(ann) + " is not a `@meta::annotation` struct",
                         span);
        return;
    }
}
std::string Checker::meta_short_type_name(const Program& program, const Type& t) {
    if (t.form == Type::Named) {
        if (const auto st = program.structures->find(t.name); st != program.structures->end()) {
            return st->second->name;
        }
        if (const auto en = program.enumerations->find(t.name);
            en != program.enumerations->end()) {
            return en->second->name;
        }
    }
    return Agni::display_type(t);
}
void Checker::fold_meta_fn_query(E& e, bool has_only, const Function& target_fn, const Type& ann_type) {
    if (!TypeMentionsParameter(ann_type) && user_annotations_checked) {
        const UserAnnotation* hit = nullptr;
        for (const auto& ua : target_fn.user_annotations) {
            if (ua.resolved_struct == ann_type.name.str()) {
                hit = &ua;
                break;
            }
        }
        if (has_only) {
            const bool found_ann = hit != nullptr;
            e->kind = Expr::Boolean;
            e->text = found_ann ? "true" : "false";
            e->constant = Wide{found_ann ? 1 : 0};
            e->type = Type{"bool"};
            e->args.clear();
            e->type_args.reset();
            e->is_place = false;
            return;
        }
        const Type opt_type = Type::compose(Type::Optional, ann_type);
        e->args.clear();
        e->type_args.reset();
        e->is_place = false;
        if (hit && hit->evaluated) {
            e->kind = Expr::Present;
            e->type = opt_type;
            e->args.push_back(clone_constant(*hit->evaluated, e->span));
        } else {
            e->kind = Expr::Null;
            e->type = opt_type;
        }
        return;
    }
    e->kind = Expr::PointerMethod;
    e->text = has_only ? "meta_fn_has_annotation" : "meta_fn_annotation";
    e->type = has_only ? Type{"bool"} : Type::compose(Type::Optional, ann_type);
    e->cast_type = ann_type;
    e->link_name = target_fn.link_name;
    e->args.clear();
    e->type_args.reset();
    e->is_place = false;
}
void Checker::fold_meta_type_query(E& e, const std::string& method, const Type& target,
                          const Type* ann_type) {
    if (method == "Type.name") {
        const Type sv_type = StringViewType(program, s, e->span);
        if (aborted()) {
            return;
        }
        e->kind = Expr::Integer;
        e->literal = Expr::Literal::Text;
        e->text = meta_short_type_name(program, target);
        e->type = sv_type;
        e->args.clear();
        e->instance_call.reset();
        e->type_args.reset();
        e->is_place = false;
        return;
    }
    const std::vector<UserAnnotation>* list = nullptr;
    if (target.form == Type::Named) {
        if (const auto st = program.structures->find(target.name);
            st != program.structures->end()) {
            list = &st->second->user_annotations;
        } else if (const auto en = program.enumerations->find(target.name);
                   en != program.enumerations->end()) {
            list = &en->second->user_annotations;
        }
    }
    const UserAnnotation* hit = nullptr;
    if (list && ann_type) {
        for (const auto& ua : *list) {
            if (ua.resolved_struct == ann_type->name.str()) {
                hit = &ua;
                break;
            }
        }
    }
    if (method == "Type.has") {
        const bool found_ann = hit != nullptr;
        e->kind = Expr::Boolean;
        e->text = found_ann ? "true" : "false";
        e->constant = Wide{found_ann ? 1 : 0};
        e->type = Type{"bool"};
        e->args.clear();
        e->instance_call.reset();
        e->type_args.reset();
        e->is_place = false;
        return;
    }
    if (!ann_type) { // only `Type.name` passes none, and it returned above
        return;
    }
    const Type opt_type = Type::compose(Type::Optional, *ann_type);
    e->args.clear();
    e->instance_call.reset();
    e->type_args.reset();
    e->is_place = false;
    if (hit && hit->evaluated) {
        e->kind = Expr::Present;
        e->type = opt_type;
        e->args.push_back(clone_constant(*hit->evaluated, e->span));
    } else {
        e->kind = Expr::Null;
        e->type = opt_type;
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
                e->span);
            return;
        }
        const Type ann_type = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
        if (aborted()) {
            return;
        }
        validate_meta_annotation_type(ann_type, e->span);
        if (aborted()) {
            return;
        }
        const auto& arg = e->args[0];
        Function* target_fn = nullptr;
        if (arg && arg->kind == Expr::Name && !scopes.HasLocalRoot(arg->text)) {
            target_fn = find_function(arg->text, arg->span);
            if (aborted()) {
                return;
            }
        }
        if (!target_fn) {
            fail_nonthrowing(
                s, "E0805",
                "`reflect::fn_annotation<A>(f)` requires a function path, not a runtime value",
                arg ? arg->span : e->span);
            return;
        }
        fold_meta_fn_query(e, false, *target_fn, ann_type);
        return;
    }
    if (name == "reflect_type_annotation" || name == "reflect_field_annotation" ||
        name == "reflect_variant_annotation") {
        const bool takes_index = name != "reflect_type_annotation";
        if (const auto* code = BuiltinArgumentError(*e, 2, takes_index ? 1 : 0)) {
            fail_nonthrowing(s, code, name + "<T, A> takes two type arguments", e->span);
            return;
        }
        const Type t = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
        if (aborted()) {
            return;
        }
        const Type ann = ResolveLocalType(program, unit, scopes, (*e->type_args)[1].type, (*e->type_args)[1].span);
        if (aborted()) {
            return;
        }
        validate_meta_annotation_type(ann, e->span);
        if (aborted()) {
            return;
        }
        if (!TypeMentionsParameter(t)) {
            if (name == "reflect_field_annotation") {
                reflect_check(t, e->span);
                if (aborted()) {
                    return;
                }
            } else if (name == "reflect_variant_annotation" && !is_meta_enum(program, t)) {
                fail_nonthrowing(s, "E0102",
                                 "type " + display_type(t) + " is not an enum (expected an `enum`)",
                                 e->span);
                return;
            }
        }
        if (takes_index) {
            expression(e->args[0], Type{"usize"});
            if (aborted()) {
                return;
            }
        }
        e->kind = Expr::PointerMethod;
        e->text = name;
        e->type = Type::compose(Type::Optional, ann);
        e->cast_type = t;
        e->type_args.reset();
        e->is_place = false;
        return;
    }
    if (const auto* code = BuiltinArgumentError(*e, 1, 0)) {
        fail_nonthrowing(s, code, name + "<T>() takes one type argument", e->span);
        return;
    }
    const Type t = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
    if (aborted()) {
        return;
    }
    if (name == "reflect_descriptor" && t.form != Type::Parameter) {
        reflect_check(t, e->span);
        if (aborted()) {
            return;
        }
    }
    e->kind = Expr::PointerMethod;
    e->text = name;
    if (name == "type_id" || name == "layout_id") {
        const auto id = name == "layout_id" ? LangItem::LayoutId : LangItem::TypeId;
        e->type = LangItemType(program, id, s, e->span);
    } else {
        e->type = name == "reflect_kind" ? Type{"u32"} : StringViewType(program, s, e->span);
    }
    if (aborted()) {
        return;
    }
    e->cast_type = t;
    e->type_args.reset();
    e->is_place = false;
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
    if (program.builtin_family(*selected->first, selected->second) != BuiltinFamily::Meta) {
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
    const auto found = meta_builtin_name(e->text);
    if (!found) {
        return false;
    }
    if (*found == "fields") {
        fail_nonthrowing(
            s, "E0805",
            "'meta::fields<T>()' can only appear as the iterable of a `const for` statement",
            e->span);
        return true;
    }
    if (*found == "variants") {
        fail_nonthrowing(
            s, "E0805",
            "'meta::variants<E>()' can only appear as the iterable of a `const for` statement",
            e->span);
        return true;
    }
    if (*found == "methods") {
        fail_nonthrowing(
            s, "E0805",
            "'meta::methods<T>()' can only appear as the iterable of a `const for` statement",
            e->span);
        return true;
    }
    if (*found == "of") {
        if (const auto* code = BuiltinArgumentError(*e, 1, 0)) {
            fail_nonthrowing(s, code, "meta::of<T>() takes one type argument and no arguments",
                             e->span);
            return true;
        }
        const Type t = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
        if (aborted()) {
            return true;
        }
        const auto* type_template = RequireLangStruct(program, LangItem::Type, s, e->span);
        if (aborted() || !type_template) {
            return true;
        }
        const Type type_inst =
            InstantiateType(program, type_template, nullptr, {t}, &unit, e->span);
        if (aborted()) {
            return true;
        }
        auto zero = make_expr();
        zero->kind = Expr::Integer;
        zero->literal = Expr::Literal::Number;
        zero->text = "0";
        zero->constant = Wide{0};
        zero->type = Type{"u8"};
        zero->span = e->span;
        e->kind = Expr::Initializer;
        e->text = type_inst.name.str();
        e->type = type_inst;
        e->args.clear();
        e->field_names = {"_sealed"};
        e->field_indices = {0};
        e->args.push_back(std::move(zero));
        e->type_args.reset();
        e->is_place = false;
        return true;
    }
    if (*found == "annotation" || *found == "has_annotation") {
        const bool has_only = *found == "has_annotation";
        if (const auto* code = BuiltinArgumentError(*e, 1, 1)) {
            fail_nonthrowing(
                s, code,
                "meta::" + *found + "<A>(f) takes one type argument and one function path",
                e->span);
            return true;
        }
        const Type ann_type = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
        if (aborted()) {
            return true;
        }
        validate_meta_annotation_type(ann_type, e->span);
        if (aborted()) {
            return true;
        }
        const auto& arg = e->args[0];
        Function* target_fn = nullptr;
        if (arg && arg->kind == Expr::Name && !scopes.HasLocalRoot(arg->text)) {
            target_fn = find_function(arg->text, arg->span);
            if (aborted()) {
                return true;
            }
        }
        if (!target_fn) {
            fail_nonthrowing(
                s, "E0805",
                "`meta::" + *found + "<A>(f)` requires a function path, not a runtime value",
                arg ? arg->span : e->span);
            return true;
        }
        fold_meta_fn_query(e, has_only, *target_fn, ann_type);
        return true;
    }
    if (const auto* code = BuiltinArgumentError(*e, 1, 0)) {
        fail_nonthrowing(s, code, "meta::has_hidden<T>() takes one type argument and no arguments",
                         e->span);
        return true;
    }
    const Type t = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
    if (aborted()) {
        return true;
    }
    if (!is_meta_record(program, t) && !is_self_record_ok(t)) {
        fail_nonthrowing(
            s, "E0102",
            "type " + display_type(t) +
                " does not implement meta::Record (expected a `struct` or `c struct`)",
            e->span);
        return true;
    }
    if (!TypeMentionsParameter(t)) {
        const bool hidden = meta_has_hidden(program, t, module.name);
        e->kind = Expr::Boolean;
        e->text = hidden ? "true" : "false";
        e->constant = Wide{hidden ? 1 : 0};
        e->type = Type{"bool"};
        e->args.clear();
        e->type_args.reset();
        e->is_place = false;
        return true;
    }
    e->kind = Expr::PointerMethod;
    e->text = "meta_has_hidden";
    e->type = Type{"bool"};
    e->cast_type = t;
    e->args.clear();
    e->type_args.reset();
    e->is_place = false;
    return true;
}
// `memory::size_of<T>()` / `memory::align_of<T>()` (spec section 13 Static assertions and
// layout queries): a usize constant when `T` is laid out here, else (a generic `T`) the
// PointerMethod lowering answers per instance (cast_type = T). No unsafe needed.
void Checker::layout_query(E& e, const std::string& name) {
    const std::string spelled = "memory::" + name;
    if (!e->args.empty()) {
        fail_nonthrowing(s, "E0127", spelled + "<T>() takes no arguments", e->span);
        return;
    }
    if (const auto* code = BuiltinArgumentError(*e, 1)) {
        fail_nonthrowing(s, code, spelled + " takes one type argument: " + spelled + "<T>()",
                         e->span);
        return;
    }
    const Type t = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
    if (aborted()) {
        return;
    }
    if (t == Type{"void"} || (t.form == Type::Array && t.length == Type::unsized)) {
        fail_nonthrowing(s, "E0102",
                         spelled + " needs a sized type; `" + display_type(t) + "` has no size",
                         e->span);
        return;
    }
    e->kind = Expr::PointerMethod;
    e->text = name;
    e->type = Type{"usize"};
    e->cast_type = t;
    e->type_args.reset();
    e->is_place = false;
    e->layout_query = true;
    std::set<std::string> open;
    if (auto laid = layout_type(t, open)) {
        if (aborted()) {
            return;
        }
        e->constant = Wide(name == "size_of" ? layout_types.alloc_size(*laid)
                                             : layout_types.alignment(*laid));
    }
}
// c-static-assert-ed4: each `.f` of a checked offset_of path links to its field
// declaration (go-to-def / hover / references), like `x.f` (EditorLinks::IndexMember); OffsetPath
// already proved every step a visible struct field.
void Checker::index_offset_path(const Expr& path, Type at) {
    if (!program.resolutions) {
        return;
    }
    std::vector<const Expr*> steps;
    for (const Expr* step = &path; step;
         step = step->kind == Expr::Member ? step->args[0].get() : nullptr) {
        steps.push_back(step);
    }
    std::reverse(steps.begin(), steps.end());
    for (const Expr* step : steps) {
        const auto found = program.structures->find(at.name);
        if (at.form != Type::Named || found == program.structures->end()) {
            return;
        }
        const auto& structure = *found->second;
        const auto name = step->kind == Expr::Member ? step->text : step->text.substr(1);
        const auto field = std::find_if(structure.fields.begin(), structure.fields.end(),
                                        [&](const Field& f) { return f.name == name; });
        if (field == structure.fields.end()) {
            return;
        }
        const auto use = MemberAfter(
            s.m_Text, step->kind == Expr::Member ? step->args[0]->span.m_End : step->span.m_Start);
        if (const auto* owner = FindUnitByModule(program, structure.module_name)) {
            IndexLink(program, s, use, describe(*owner, structure, *field));
        }
        at = field->type;
    }
}
// `memory::offset_of<T>(.field.path)`: a usize constant (OffsetPath, D669).
void Checker::offset_query(E& e) {
    if (const auto* code = BuiltinArgumentError(*e, 1)) {
        fail_nonthrowing(s, code,
                         "memory::offset_of takes one type argument: memory::offset_of<T>(.f)",
                         e->span);
        return;
    }
    if (e->args.size() != 1) {
        fail_nonthrowing(s, "E0834", "memory::offset_of<T>(.field.path) takes one field path",
                         e->span);
        return;
    }
    const Type root = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
    if (aborted()) {
        return;
    }
    const uint64_t offset = OffsetPath(program, unit, root, *e);
    if (aborted()) {
        return;
    }
    index_offset_path(*e->args[0], root);
    e->kind = Expr::Integer;
    e->literal = Expr::Literal::Number;
    e->text = std::to_string(offset);
    e->type = Type{"usize"};
    e->constant = Wide(offset);
    e->args.clear();
    e->type_args.reset();
    e->is_place = false;
    e->layout_query = true;
}
// `static_assert(condition, "message");` (spec section 13): a section 5 constant bool;
// false or not constant = E0835 with the message. A block statement becomes the constant
// `true` (no code); a module item is checked after the bodies' signatures resolve.
// keep_operands: the checked condition stays so the LSP can hover the folded layout queries
// inside it (c-static-assert-ed3 module items, c-raw-mem-ed4 block statements).
// L3 (D638): `assert(cond)` / `assert(cond, "message")`, a builtin on in every profile:
// false panics P0009 at the call with the message and the condition's source text. Becomes
// Expr::PointerMethod "assert" (args = the condition); link_name carries the whole panic
// text, fixed at compile time (a lazy `$"..."` message waits, hardening-debt L3).
void Checker::assertion(E& e) {
    const bool wrong_count = e->args.empty() || e->args.size() > 2;
    if (wrong_count || (e->args.size() == 2 && (e->args[1]->literal != Expr::Literal::Text ||
                                                e->args[1]->kind != Expr::Integer))) {
        fail_nonthrowing(s, wrong_count ? "E0127" : "E0102",
                         "assert takes a condition and an optional string literal message",
                         e->span);
        return;
    }
    expression(e->args[0], Type{"bool"});
    if (aborted()) {
        return;
    }
    const auto& span = e->args[0]->span;
    std::string condition = s.m_Text.substr(span.m_Start, span.m_End - span.m_Start);
    for (auto& c : condition) {
        c = c == '\n' || c == '\r' || c == '\t' ? ' ' : c;
    }
    std::string text = "P0009: assertion failed: ";
    text += e->args.size() == 2 ? e->args[1]->text + " (" + condition + ")" : condition;
    e->args.resize(1);
    e->kind = Expr::PointerMethod;
    e->text = "assert";
    e->link_name = text;
    e->type = Type{"void"};
    e->is_place = false;
}
// RF2.d.6 (D1099): whether `e` reads a field / element of a literal aggregate (a composite
// constant's copied tree: `P.x`, `ARR[1]`).
bool Checker::reads_literal_part(const Expr& e) {
    if (e.kind == Expr::Variant || (e.kind == Expr::PointerMethod &&
                                    (e.text == "distinct_repr" || e.text == "enum_from_raw"))) {
        return true;
    }
    if ((e.kind == Expr::Member || e.kind == Expr::Index) && !e.args.empty() && e.args[0]) {
        const Expr* base = e.args[0].get();
        // Rvalue field and array access materialize the copied literal in a temporary.
        while ((base->kind == Expr::Member || base->kind == Expr::Index ||
                base->kind == Expr::Temporary) &&
               !base->args.empty() && base->args[0]) {
            base = base->args[0].get();
        }
        if (base->kind == Expr::Initializer || base->kind == Expr::ArrayLiteral ||
            base->kind == Expr::ArrayRepeat) {
            return true;
        }
    }
    return std::any_of(e.args.begin(), e.args.end(),
                       [](const E& arg) { return arg && reads_literal_part(*arg); });
}
// UA2 / P1: `e` asks `meta::has_hidden`, a `meta::Type` query, or a generic `const fn`
// call about a type that mentions a type parameter, so it folds only per instance. A bare
// generic layout query (`size_of<T>` etc.) stays E0835 (test_static_assert pins it).
bool Checker::asks_generic_query(const Expr& e) const {
    if (e.kind == Expr::PointerMethod && e.text == "meta_has_hidden" &&
        TypeMentionsParameter(e.cast_type)) {
        return true;
    }
    if (e.kind == Expr::Call && e.instance_call && e.instance_call->generic) {
        const Function* g = e.instance_call->generic;
        const bool meta_type_query = g->builtin &&
                                     program.builtin_family(*g) == BuiltinFamily::Meta &&
                                     g->name.starts_with("Type.");
        const bool parametric_arg =
            std::ranges::any_of(e.instance_call->args,
                                [](const Type& t) { return TypeMentionsParameter(t); }) ||
            (!e.args.empty() && e.args[0] && TypeMentionsParameter(e.args[0]->type));
        if (meta_type_query && parametric_arg) {
            return true;
        }
        if (const_callee(e, true) != nullptr &&
            std::ranges::any_of(e.instance_call->args,
                                [](const Type& t) { return TypeMentionsParameter(t); })) {
            return true;
        }
    }
    return std::any_of(e.args.begin(), e.args.end(),
                       [this](const auto& a) { return a && asks_generic_query(*a); });
}
void Checker::static_assertion(E& e, bool keep_operands) {
    const bool wrong_count = e->args.size() != 2;
    if (wrong_count || e->args[1]->literal != Expr::Literal::Text ||
        e->args[1]->kind != Expr::Integer) {
        fail_nonthrowing(s, wrong_count ? "E0127" : "E0102",
                         "static_assert takes a condition and a string literal message", e->span);
        return;
    }
    expression(e->args[0], Type{"bool"});
    if (aborted()) {
        return;
    }
    const std::string& message = e->args[1]->text;
    const bool defer_generic =
        keep_operands && current_function && asks_generic_query(*e->args[0]);
    if (!defer_generic) {
        run_const_calls(e->args[0], "static_assert"); // L-7 slice 3: const fn calls
        if (aborted()) {
            return;
        }
        if (!e->args[0]->constant && reads_literal_part(*e->args[0])) {
            // RF2.d.6 (D1099): a field / element of a composite constant (`P.x == 1`, its use a
            // copied literal tree) folds through the interpreter; anything else stays E0835.
            const auto hooks = const_generics();
            const auto outcome = const_eval::expression(
                *e->args[0], [&](const Expr& call) { return const_callee(call, false); },
                &hooks);
            if (outcome.error.empty() && outcome.value) {
                e->args[0]->constant = *outcome.value;
            }
        }
    }
    if (!e->args[0]->constant && defer_generic) {
        // UA2: the condition holds per instance (`!meta::has_hidden<Self>()` in a default
        // interface body); the program pass checks it at each conformance / concrete call.
        fn_static_assert_reqs.push_back(
            {current_function, e->args[0].get(), message, module.name});
        e->kind = Expr::Boolean;
        e->text = "true";
        // The instantiator re-checks it in every instance it clones (codegen/instances.cpp),
        // which also covers instances this pass cannot see (a generic conformance's target,
        // a generic caller forwarding its parameter).
        e->link_name = std::string(deferred_static_assert_mark);
        e->type = Type{"bool"};
        e->constant = Wide(1);
        e->is_place = false;
        return;
    }
    if (!e->args[0]->constant) {
        fail_nonthrowing(s, "E0835", "static_assert condition is not a constant: " + message,
                         e->args[0]->span);
        return;
    }
    if (*e->args[0]->constant == 0) {
        fail_nonthrowing(s, "E0835", "static_assert failed: " + message, e->args[0]->span);
        return;
    }
    e->kind = Expr::Boolean;
    e->text = "true";
    if (!keep_operands) {
        e->args.clear();
    }
    e->type = Type{"bool"};
    e->constant = Wide(1);
    e->is_place = false;
}
// H2.3b (spec section 15 Raw memory rules 3 / 4 / 7): the byte-level operations, rewritten
// to Expr::PointerMethod (text = the name, cast_type = the target / element type).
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
                s, diagnostic_rules::missing_unsafe, e->span,
                "'memory::transmute' requires an `unsafe { }` block (the bytes must be a "
                "valid value of the target type); use memory::bitcast for Plain types",
                "unsafe-operation",
                "Verify the operation's safety requirements before introducing an unsafe block."));
        return;
    }
    const size_t want = name == "zeroed" || name == "c_zeroed" ? 0
                        : name == "read_from"                  ? 2
                                                               : 1;
    if (e->args.size() != want) {
        fail_nonthrowing(s, "E0127",
                         spelled + " takes " +
                             (want == 0   ? std::string("no arguments")
                              : want == 1 ? std::string("one argument")
                                          : std::string("two arguments: (bytes, offset)")),
                         e->span);
        return;
    }
    std::optional<Type> target;
    if (e->type_args) {
        if (const auto* code = BuiltinArgumentError(*e, 1)) {
            fail_nonthrowing(s, code, spelled + " takes one type argument", e->span);
            return;
        }
        target = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
        if (aborted()) {
            return;
        }
    } else if (!view) {
        fail_nonthrowing(s, "E0127",
                         spelled + " needs its type argument: " + spelled + "<T>(..)", e->span);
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
            fail_nonthrowing(s, "E0102", spelled + " needs a sized target type", e->span);
            return;
        }
        expression(e->args[0]);
        if (aborted()) {
            return;
        }
        const Type& from = e->args[0]->type;
        if (name == "bitcast") {
            if (!PlainType(program, from)) {
                not_plain(from, e->args[0]->span);
                return;
            }
            if (!PlainType(program, *target)) {
                not_plain(*target, e->span);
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
                e->span);
            return;
        }
        produced = *target;
    } else if (view) {
        const bool mut = name == "bytes_of_mut";
        expression(e->args[0]);
        if (aborted()) {
            return;
        }
        const Type& reference = e->args[0]->type;
        if (mut ? reference.form != Type::MutableReference : !reference.reference()) {
            fail_nonthrowing(
                s, "E0102",
                spelled + " takes " + (mut ? "a `&mut` reference" : "a reference") + ": " +
                    spelled + (mut ? "(&mut v)" : "(&v)"),
                e->args[0]->span);
            return;
        }
        const Type& pointee = *reference.element;
        if (target && *target != pointee) {
            fail_nonthrowing(
                s, "E0102",
                spelled + "<" + display_type(*target) + "> takes a reference to `" +
                    display_type(*target) + "`",
                e->args[0]->span);
            return;
        }
        if (!PlainType(program, pointee)) {
            not_plain(pointee, e->args[0]->span);
            return;
        }
        target = pointee;
        produced = Type::compose(mut ? Type::MutableReference : Type::SharedReference,
                                 Type::array(Type{"u8"}, Type::unsized));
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
                e->span);
            return;
        }
        produced = *target;
    } else {
        if (!PlainType(program, *target)) {
            not_plain(*target, e->span);
            return;
        }
        if (name == "read_from") {
            expression(e->args[0], Type::compose(Type::SharedReference,
                                                 Type::array(Type{"u8"}, Type::unsized)));
            if (aborted()) {
                return;
            }
            expression(e->args[1], Type{"usize"});
            if (aborted()) {
                return;
            }
        }
        produced = *target;
    }
    e->kind = Expr::PointerMethod;
    e->text = name;
    e->type = produced;
    e->cast_type = *target;
    e->type_args.reset();
    e->is_place = false;
}
// H2.2a slice 2 + H2.2b: the compiler-provided `std::memory` functions (history.md#raw-memory
// Unsafe operations rows 5 / 6, Provenance lowering). Rewritten to Expr::PointerMethod
// (text = the function name, args as written); false for any other call.
// SA.6 slice 3 (D-C296): calls bind by the `@runtime::builtin` declaration (std::memory::core
// declares them bodiless; the facade re-exports them), not by a name list.
bool Checker::memory_intrinsic_declared(const Module& owner, const std::string& name) const {
    const auto family = program.builtin_family(owner, name);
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
                s, diagnostic_rules::missing_unsafe, e->span,
                "'" + spelled +
                    "' requires an `unsafe { }` block (the pointer must come from "
                    "memory::alloc / realloc with the same size and align)",
                "unsafe-operation",
                "Verify the operation's safety requirements before introducing an unsafe block."));
        return;
    }
    if (e->type_args) {
        fail_nonthrowing(s, "E0127", spelled + " takes no type arguments", e->span);
        return;
    }
    const size_t want = name == "alloc" ? 2 : name == "free" ? 3 : 4;
    if (e->args.size() != want) {
        fail_nonthrowing(s, "E0127", spelled + " takes " + std::to_string(want) + " arguments",
                         e->span);
        return;
    }
    const auto byte_pointer = Type::compose(Type::Pointer, Type{"u8"});
    size_t align_at = 1;
    if (name != "alloc") {
        expression(e->args[0], byte_pointer);
        if (aborted()) {
            return;
        }
        align_at = 2;
    }
    for (size_t i = name == "alloc" ? 0 : 1; i < want; ++i) {
        expression(e->args[i], Type{"usize"});
        if (aborted()) {
            return;
        }
    }
    if (const auto& align = e->args[align_at]->constant) {
        const Wide value = *align;
        if (value <= 0 || (value & (value - 1)) != 0) {
            fail_nonthrowing(s, "E0844",
                             spelled + " alignment must be a power of two (1, 2, 4, ..)",
                             e->args[align_at]->span);
            return;
        }
    }
    e->kind = Expr::PointerMethod;
    e->text = name;
    e->type = name == "free" ? Type{"void"} : Type::compose(Type::Optional, byte_pointer);
    e->is_place = false;
}
bool Checker::memory_intrinsic(E& e, const std::optional<Type>& expected) {
    const auto found = memory_intrinsic_name(e->text);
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
            fail_nonthrowing(s, code, "uninit_value<T>() takes one type argument", e->span);
            return true;
        }
        const Type t = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
        if (aborted()) {
            return true;
        }
        e->kind = Expr::PointerMethod;
        e->type = t;
        e->cast_type = e->type;
        e->type_args.reset();
        e->is_place = false;
        return true;
    }
    if (name == "black_box") {
        if (e->args.size() != 1) {
            fail_nonthrowing(s, "E0127", "hint::black_box takes one argument", e->span);
            return true;
        }
        std::optional<Type> explicit_type;
        if (e->type_args) {
            if (const auto* code = BuiltinArgumentError(*e, 1)) {
                fail_nonthrowing(s, code, "hint::black_box takes at most one type argument",
                                 e->span);
                return true;
            }
            explicit_type = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
            if (aborted()) {
                return true;
            }
        }
        const auto inner_expected = explicit_type ? explicit_type : expected;
        expression(e->args[0], inner_expected);
        if (aborted()) {
            return true;
        }
        const Type result_type = explicit_type ? *explicit_type : e->args[0]->type;
        if (result_type.name == "void") {
            fail_nonthrowing(s, "E0102", "hint::black_box cannot take void", e->span);
            return true;
        }
        e->kind = Expr::PointerMethod;
        e->text = "black_box";
        e->type = result_type;
        e->cast_type = result_type;
        e->type_args.reset();
        e->is_place = false;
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
                s, diagnostic_rules::missing_unsafe, e->span,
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
    if (e->args.size() != want) {
        fail_nonthrowing(s, "E0127",
                         spelled + (want == 1 ? " takes one argument" : " takes three arguments"),
                         e->span);
        return true;
    }
    std::optional<Type> element;
    if (e->type_args) {
        if (const auto* code = BuiltinArgumentError(*e, 1)) {
            fail_nonthrowing(s, code, spelled + " takes one type argument", e->span);
            return true;
        }
        element = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
        if (aborted()) {
            return true;
        }
    } else if (maker) {
        fail_nonthrowing(s, "E0127",
                         spelled + " needs the pointee type: " + spelled + "<T>(address)",
                         e->span);
        return true;
    }
    Type call_type{"void"};
    if (maker) {
        expression(e->args[0], Type{"usize"});
        if (aborted()) {
            return true;
        }
        call_type = Type::compose(Type::Pointer, *element);
    } else if (name == "forget") {
        if (element) {
            expression(e->args[0], *element);
        } else {
            expression(e->args[0]);
        }
        if (aborted()) {
            return true;
        }
        // D584: a Linear value ends only through its consuming API, never a safe leak.
        // D659: checked on the value's whole type, so wrapping it does not hide it.
        std::optional<std::unordered_set<std::string_view>> seen;
        if (holds_linear(e->args[0]->type, seen)) {
            fail_nonthrowing(s, "E0102",
                             "memory::forget cannot end a Linear value (or one holding a Linear "
                             "value); use its consuming API",
                             e->span);
            return true;
        }
        // D1092: only drop glue can release optional linear fields and
        // cancel opaque frames. A safe leak would skip it.
        if (e->args[0]->type.contains_released_linear()) {
            fail_nonthrowing(
                s, "E0102",
                "memory::forget cannot end a value whose cleanup may release a Linear "
                "value; let it drop",
                e->span);
            return true;
        }
    } else {
        // copy(src: const T*, dst: T*, count) / set_bytes(dst: T*, value: u8, count).
        const bool fill = name == "set_bytes";
        if (element) {
            expression(e->args[0],
                       Type::compose(fill ? Type::Pointer : Type::ConstPointer, *element));
            if (aborted()) {
                return true;
            }
        } else {
            expression(e->args[0]);
            if (aborted()) {
                return true;
            }
            if (!e->args[0]->type.pointer()) {
                fail_nonthrowing(s, "E0102", spelled + " takes a pointer first", e->args[0]->span);
                return true;
            }
            element = *e->args[0]->type.element;
        }
        if (fill && e->args[0]->type.form != Type::Pointer) {
            fail_nonthrowing(s, "E0102",
                             "memory::set_bytes writes; it needs a `T*`, not `const T*`",
                             e->args[0]->span);
            return true;
        }
        if (*element == Type{"void"}) {
            fail_nonthrowing(
                s, "E0102",
                spelled + " needs a sized pointee; cast `void*` with cast<u8>() first", e->span);
            return true;
        }
        if (fill) {
            expression(e->args[1], Type{"u8"});
        } else {
            expression(e->args[1], Type::compose(Type::Pointer, *element));
        }
        if (aborted()) {
            return true;
        }
        expression(e->args[2], Type{"usize"});
        if (aborted()) {
            return true;
        }
    }
    e->kind = Expr::PointerMethod;
    e->text = name;
    e->type = call_type;
    e->type_args.reset();
    e->is_place = false;
    return true;
}

}  // namespace Agni
