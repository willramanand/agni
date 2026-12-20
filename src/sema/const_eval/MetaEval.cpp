#include "sema/const_eval/Internal.hpp"

#include "sema/reflection.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace Agni::const_eval::internal {

Value Machine::annotation_lookup(const std::vector<UserAnnotation>* list, const Type& ann,
                                 bool has_only) {
    const UserAnnotation* hit = nullptr;
    if (list) {
        for (const auto& ua : *list) {
            if (ua.resolved_struct == ann.name.str()) {
                hit = &ua;
                break;
            }
        }
    }
    if (has_only) {
        return Value{Wide{hit ? 1 : 0}};
    }
    if (hit && hit->evaluated) {
        Value out(1);
        out.parts.push_back(eval(*hit->evaluated));
        return out;
    }
    return Value{0};
}

Value Machine::meta_call(const Expr& e) {
    if (!generics || !generics->program) {
        fail("std::meta queries cannot run here at compile time", e.span);
        return {};
    }
    const Program& prog = *generics->program;
    const std::string& method = e.instance_call->generic->name;
    if (method.starts_with("Field.")) {
        const MetaScope* scope = e.args.empty() ? nullptr : find_meta_scope(e.args[0]->symbol);
        if (!scope || (scope->kind != MetaScope::Kind::StructField &&
                       scope->kind != MetaScope::Kind::VariantField)) {
            fail("`meta::Field` method has no enclosing `const for` iteration", e.span);
            return {};
        }
        const Field& fld =
            scope->kind == MetaScope::Kind::VariantField
                ? scope->enumeration->variants[scope->variant_index].fields[scope->index]
                : scope->structure->fields[scope->index];
        if (method == "Field.name") {
            if (!charge(std::max<uint64_t>(1, fld.name.size()), e.span)) {
                return {};
            }
            Value v;
            v.text = fld.name;
            return v;
        }
        if (method == "Field.index") {
            return Value{Wide(scope->index)};
        }
        if (method == "Field.offset") {
            if (scope->kind != MetaScope::Kind::StructField) {
                fail("`meta::Field.offset` only applies to struct fields", e.span);
                return {};
            }
            return Value{Wide(meta_field_offset(prog, scope->target_type, scope->index))};
        }
        if (method == "Field.is") {
            const Type want = concrete(e.instance_call->args[2]);
            return Value{Wide{scope->field_type == want ? 1 : 0}};
        }
        if (method == "Field.has" || method == "Field.annotation") {
            const Type ann = concrete(e.instance_call->args[2]);
            return annotation_lookup(&fld.user_annotations, ann, method == "Field.has");
        }
        if (method == "Field.has_default" || method == "Field.default") {
            const Structure* own = scope->structure ? (scope->structure->instance_of
                                                           ? scope->structure->instance_of
                                                           : scope->structure)
                                                    : nullptr;
            const bool has_def = scope->kind == MetaScope::Kind::StructField &&
                                 own != nullptr && scope->index < own->fields.size() &&
                                 own->fields[scope->index].has_default;
            if (method == "Field.has_default") {
                return Value{Wide{has_def ? 1 : 0}};
            }
            if (!has_def) {
                fail("`meta::Field.default` called on field '" + fld.name +
                         "' which has no default value",
                     e.span);
                return {};
            }
            const std::string cname = default_constant_name(own->name, fld.name);
            for (const auto& u : prog.units) {
                if (u->module.name != own->module_name) {
                    continue;
                }
                for (const auto& c : u->module.constants) {
                    if (c.name == cname && c.expr) {
                        return eval(*c.expr);
                    }
                }
            }
            fail("`meta::Field.default` could not resolve default value for field '" +
                     fld.name + "'",
                 e.span);
            return {};
        }
        fail("borrow method `" + method + "` cannot run inside a `const fn`", e.span);
        return {};
    }
    if (method.starts_with("Variant.")) {
        const MetaScope* scope = e.args.empty() ? nullptr : find_meta_scope(e.args[0]->symbol);
        if (!scope || scope->kind != MetaScope::Kind::Variant) {
            fail("`meta::Variant` method has no enclosing `const for` iteration", e.span);
            return {};
        }
        const Variant& var = scope->enumeration->variants[scope->variant_index];
        if (method == "Variant.name") {
            if (!charge(std::max<uint64_t>(1, var.name.size()), e.span)) {
                return {};
            }
            Value v;
            v.text = var.name;
            return v;
        }
        if (method == "Variant.tag") {
            return Value{Wide(scope->variant_index)};
        }
        if (method == "Variant.has" || method == "Variant.annotation") {
            const Type ann = concrete(e.instance_call->args[1]);
            return annotation_lookup(&var.user_annotations, ann, method == "Variant.has");
        }
        fail("borrow method `" + method + "` cannot run inside a `const fn`", e.span);
        return {};
    }
    if (method.starts_with("Method.")) {
        const MetaScope* scope = e.args.empty() ? nullptr : find_meta_scope(e.args[0]->symbol);
        if (!scope || scope->kind != MetaScope::Kind::Method || !scope->method) {
            fail("`meta::Method` method has no enclosing `const for` iteration", e.span);
            return {};
        }
        if (method == "Method.name") {
            if (!charge(std::max<uint64_t>(1, scope->method_short_name.size()), e.span)) {
                return {};
            }
            Value v;
            v.text = scope->method_short_name;
            return v;
        }
        if (method == "Method.index") {
            return Value{Wide(scope->index)};
        }
        if (method == "Method.arity") {
            return Value{Wide(scope->method->parameters.size())};
        }
        if (method == "Method.has_receiver") {
            return Value{Wide{scope->method->receiver ? 1 : 0}};
        }
        if (method == "Method.has" || method == "Method.annotation") {
            const Type ann = concrete(e.instance_call->args[1]);
            return annotation_lookup(&scope->method->user_annotations, ann,
                                     method == "Method.has");
        }
        fail("method `" + method + "` cannot run inside a `const fn`", e.span);
        return {};
    }
    if (method.starts_with("Type.")) {
        Type target = concrete(e.args[0]->type);
        if (target.form == Type::Named && prog.structures) {
            if (const auto st = prog.structures->find(target.name);
                st != prog.structures->end() && !st->second->instance_args.empty()) {
                target = concrete(st->second->instance_args[0]);
            }
        }
        if (method == "Type.name") {
            const std::string s = short_type_name(prog, target);
            if (!charge(std::max<uint64_t>(1, s.size()), e.span)) {
                return {};
            }
            Value v;
            v.text = s;
            return v;
        }
        const Type ann = concrete(e.instance_call->args[1]);
        const std::vector<UserAnnotation>* list = nullptr;
        if (target.form == Type::Named) {
            if (const auto st = prog.structures->find(target.name);
                st != prog.structures->end()) {
                list = &st->second->user_annotations;
            } else if (const auto en = prog.enumerations->find(target.name);
                       en != prog.enumerations->end()) {
                list = &en->second->user_annotations;
            }
        }
        return annotation_lookup(list, ann, method == "Type.has");
    }
    fail("unsupported std::meta call '" + method + "' in const fn", e.span);
    return {};
}

Flow Machine::const_for_statement(const Stmt& st) {
    if (!st.const_for || !generics || !generics->program) {
        fail("`const for` requires a resolved compile-time program context", st.span);
        return Flow::Normal;
    }
    const Program& prog = *generics->program;
    const auto run_body = [&](Flow& out_flow) -> bool {
        const Flow f = st.body ? statement(*st.body) : Flow::Normal;
        if (failed()) {
            return false;
        }
        if (f == Flow::Return) {
            out_flow = Flow::Return;
            return false;
        }
        if (f == Flow::Break) {
            return false;
        }
        return true;
    };
    if (st.const_for->kind == Stmt::ConstForInfo::Kind::Variants) {
        const Type target = concrete(st.const_for->target_type);
        if (!prog.enumerations) {
            fail("`const for` enum target was not resolved", st.span);
            return Flow::Normal;
        }
        const auto en = prog.enumerations->find(target.name);
        if (en == prog.enumerations->end()) {
            fail("`const for` enum target was not resolved", st.span);
            return Flow::Normal;
        }
        const Enumeration* en_ptr = en->second;
        Flow exit_flow = Flow::Normal;
        for (size_t vi = 0; vi < en_ptr->variants.size(); ++vi) {
            if (en_ptr->variants[vi].inactive) {
                continue;
            }
            MetaScope scope;
            scope.kind = MetaScope::Kind::Variant;
            scope.symbol = st.symbol;
            scope.target_type = target;
            scope.index = vi;
            scope.enumeration = en_ptr;
            scope.variant_index = vi;
            meta_scopes.push_back(std::move(scope));
            const bool keep_going = run_body(exit_flow);
            meta_scopes.pop_back();
            if (failed()) {
                return Flow::Normal;
            }
            if (exit_flow == Flow::Return) {
                return Flow::Return;
            }
            if (!keep_going) {
                break;
            }
        }
        return Flow::Normal;
    }
    if (st.const_for->kind == Stmt::ConstForInfo::Kind::VariantFields) {
        const MetaScope* parent = find_meta_scope(st.const_for->parent_variant_symbol);
        if (!parent || parent->kind != MetaScope::Kind::Variant || !parent->enumeration) {
            fail("`v.fields()` requires an enclosing `meta::variants` `const for` loop",
                 st.span);
            return Flow::Normal;
        }
        // Copy parent values before pushing onto `meta_scopes` (push_back may reallocate).
        const Enumeration* parent_enum = parent->enumeration;
        const size_t parent_vi = parent->variant_index;
        const Type parent_target = parent->target_type;
        const auto& fields = parent_enum->variants[parent_vi].fields;
        Flow exit_flow = Flow::Normal;
        for (size_t fi = 0; fi < fields.size(); ++fi) {
            MetaScope scope;
            scope.kind = MetaScope::Kind::VariantField;
            scope.symbol = st.symbol;
            scope.param_name = st.const_for->param_name;
            scope.target_type = parent_target;
            scope.field_type = fields[fi].type;
            scope.index = fi;
            scope.enumeration = parent_enum;
            scope.variant_index = parent_vi;
            meta_scopes.push_back(std::move(scope));
            const bool keep_going = run_body(exit_flow);
            meta_scopes.pop_back();
            if (failed()) {
                return Flow::Normal;
            }
            if (exit_flow == Flow::Return) {
                return Flow::Return;
            }
            if (!keep_going) {
                break;
            }
        }
        return Flow::Normal;
    }
    if (st.const_for->kind == Stmt::ConstForInfo::Kind::MethodSig) {
        fail("`m.match_fn*()` cannot run inside a `const fn`", st.span);
        return Flow::Normal;
    }
    const Type target = concrete(st.const_for->target_type);
    if (!prog.structures) {
        fail("`const for` record target was not resolved", st.span);
        return Flow::Normal;
    }
    const auto found_st = prog.structures->find(target.name);
    if (found_st == prog.structures->end()) {
        fail("`const for` record target was not resolved", st.span);
        return Flow::Normal;
    }
    const Structure* st_ptr = found_st->second;
    if (st.const_for->kind == Stmt::ConstForInfo::Kind::Methods) {
        const auto methods = meta_collect_methods(prog, *st_ptr, generics->site_module);
        Flow exit_flow = Flow::Normal;
        for (size_t i = 0; i < methods.size(); ++i) {
            MetaScope scope;
            scope.kind = MetaScope::Kind::Method;
            scope.symbol = st.symbol;
            scope.target_type = target;
            scope.index = i;
            scope.structure = st_ptr;
            scope.method = methods[i].fn;
            scope.method_short_name = methods[i].short_name;
            meta_scopes.push_back(std::move(scope));
            const bool keep_going = run_body(exit_flow);
            meta_scopes.pop_back();
            if (failed()) {
                return Flow::Normal;
            }
            if (exit_flow == Flow::Return) {
                return Flow::Return;
            }
            if (!keep_going) {
                break;
            }
        }
        return Flow::Normal;
    }
    Flow exit_flow = Flow::Normal;
    for (size_t i = 0; i < st_ptr->fields.size(); ++i) {
        if (!meta_field_visible(*st_ptr, st_ptr->fields[i], generics->site_module)) {
            continue;
        }
        MetaScope scope;
        scope.kind = MetaScope::Kind::StructField;
        scope.symbol = st.symbol;
        scope.param_name = st.const_for->param_name;
        scope.target_type = target;
        scope.field_type = st_ptr->fields[i].type;
        scope.index = i;
        scope.structure = st_ptr;
        meta_scopes.push_back(std::move(scope));
        const bool keep_going = run_body(exit_flow);
        meta_scopes.pop_back();
        if (failed()) {
            return Flow::Normal;
        }
        if (exit_flow == Flow::Return) {
            return Flow::Return;
        }
        if (!keep_going) {
            break;
        }
    }
    return Flow::Normal;
}

} // namespace Agni::const_eval::internal
