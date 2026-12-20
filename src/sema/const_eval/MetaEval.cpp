#include "sema/const_eval/Internal.hpp"

#include "sema/Reflection.hpp"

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
            if (ua.m_ResolvedStruct == ann.m_Name.Str()) {
                hit = &ua;
                break;
            }
        }
    }
    if (has_only) {
        return Value{Wide{hit ? 1 : 0}};
    }
    if (hit && hit->m_Evaluated) {
        Value out(1);
        out.parts.push_back(eval(*hit->m_Evaluated));
        return out;
    }
    return Value{0};
}

Value Machine::meta_call(const Expr& e) {
    if (!generics || !generics->program) {
        fail("std::meta queries cannot run here at compile time", e.m_Span);
        return {};
    }
    const Program& prog = *generics->program;
    const std::string& method = e.m_InstanceCall->m_Generic->m_Name;
    if (method.starts_with("Field.")) {
        const MetaScope* scope = e.m_Args.empty() ? nullptr : find_meta_scope(e.m_Args[0]->m_Symbol);
        if (!scope || (scope->kind != MetaScope::Kind::StructField &&
                       scope->kind != MetaScope::Kind::VariantField)) {
            fail("`meta::Field` method has no enclosing `const for` iteration", e.m_Span);
            return {};
        }
        const Field& fld =
            scope->kind == MetaScope::Kind::VariantField
                ? scope->enumeration->m_Variants[scope->variant_index].m_Fields[scope->index]
                : scope->structure->m_Fields[scope->index];
        if (method == "Field.name") {
            if (!charge(std::max<uint64_t>(1, fld.m_Name.size()), e.m_Span)) {
                return {};
            }
            Value v;
            v.text = fld.m_Name;
            return v;
        }
        if (method == "Field.index") {
            return Value{Wide(scope->index)};
        }
        if (method == "Field.offset") {
            if (scope->kind != MetaScope::Kind::StructField) {
                fail("`meta::Field.offset` only applies to struct fields", e.m_Span);
                return {};
            }
            return Value{Wide(meta_field_offset(prog, scope->target_type, scope->index))};
        }
        if (method == "Field.is") {
            const Type want = concrete(e.m_InstanceCall->m_Args[2]);
            return Value{Wide{scope->field_type == want ? 1 : 0}};
        }
        if (method == "Field.has" || method == "Field.annotation") {
            const Type ann = concrete(e.m_InstanceCall->m_Args[2]);
            return annotation_lookup(&fld.m_UserAnnotations, ann, method == "Field.has");
        }
        if (method == "Field.has_default" || method == "Field.default") {
            const Structure* own = scope->structure ? (scope->structure->m_InstanceOf
                                                           ? scope->structure->m_InstanceOf
                                                           : scope->structure)
                                                    : nullptr;
            const bool has_def = scope->kind == MetaScope::Kind::StructField &&
                                 own != nullptr && scope->index < own->m_Fields.size() &&
                                 own->m_Fields[scope->index].m_HasDefault;
            if (method == "Field.has_default") {
                return Value{Wide{has_def ? 1 : 0}};
            }
            if (!has_def) {
                fail("`meta::Field.default` called on field '" + fld.m_Name +
                         "' which has no default value",
                     e.m_Span);
                return {};
            }
            const std::string cname = DefaultConstantName(own->m_Name, fld.m_Name);
            for (const auto& u : prog.m_Units) {
                if (u->m_Module.m_Name != own->m_ModuleName) {
                    continue;
                }
                for (const auto& c : u->m_Module.m_Constants) {
                    if (c.m_Name == cname && c.m_Expr) {
                        return eval(*c.m_Expr);
                    }
                }
            }
            fail("`meta::Field.default` could not resolve default value for field '" +
                     fld.m_Name + "'",
                 e.m_Span);
            return {};
        }
        fail("borrow method `" + method + "` cannot run inside a `const fn`", e.m_Span);
        return {};
    }
    if (method.starts_with("Variant.")) {
        const MetaScope* scope = e.m_Args.empty() ? nullptr : find_meta_scope(e.m_Args[0]->m_Symbol);
        if (!scope || scope->kind != MetaScope::Kind::Variant) {
            fail("`meta::Variant` method has no enclosing `const for` iteration", e.m_Span);
            return {};
        }
        const Variant& var = scope->enumeration->m_Variants[scope->variant_index];
        if (method == "Variant.name") {
            if (!charge(std::max<uint64_t>(1, var.m_Name.size()), e.m_Span)) {
                return {};
            }
            Value v;
            v.text = var.m_Name;
            return v;
        }
        if (method == "Variant.tag") {
            return Value{Wide(scope->variant_index)};
        }
        if (method == "Variant.has" || method == "Variant.annotation") {
            const Type ann = concrete(e.m_InstanceCall->m_Args[1]);
            return annotation_lookup(&var.m_UserAnnotations, ann, method == "Variant.has");
        }
        fail("borrow method `" + method + "` cannot run inside a `const fn`", e.m_Span);
        return {};
    }
    if (method.starts_with("Method.")) {
        const MetaScope* scope = e.m_Args.empty() ? nullptr : find_meta_scope(e.m_Args[0]->m_Symbol);
        if (!scope || scope->kind != MetaScope::Kind::Method || !scope->method) {
            fail("`meta::Method` method has no enclosing `const for` iteration", e.m_Span);
            return {};
        }
        if (method == "Method.name") {
            if (!charge(std::max<uint64_t>(1, scope->method_short_name.size()), e.m_Span)) {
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
            return Value{Wide(scope->method->m_Parameters.size())};
        }
        if (method == "Method.has_receiver") {
            return Value{Wide{scope->method->m_Receiver ? 1 : 0}};
        }
        if (method == "Method.has" || method == "Method.annotation") {
            const Type ann = concrete(e.m_InstanceCall->m_Args[1]);
            return annotation_lookup(&scope->method->m_UserAnnotations, ann,
                                     method == "Method.has");
        }
        fail("method `" + method + "` cannot run inside a `const fn`", e.m_Span);
        return {};
    }
    if (method.starts_with("Type.")) {
        Type target = concrete(e.m_Args[0]->m_Type);
        if (target.m_Form == Type::Form::Named && prog.m_Structures) {
            if (const auto st = prog.m_Structures->find(target.m_Name);
                st != prog.m_Structures->end() && !st->second->m_InstanceArgs.empty()) {
                target = concrete(st->second->m_InstanceArgs[0]);
            }
        }
        if (method == "Type.name") {
            const std::string s = short_type_name(prog, target);
            if (!charge(std::max<uint64_t>(1, s.size()), e.m_Span)) {
                return {};
            }
            Value v;
            v.text = s;
            return v;
        }
        const Type ann = concrete(e.m_InstanceCall->m_Args[1]);
        const std::vector<UserAnnotation>* list = nullptr;
        if (target.m_Form == Type::Form::Named) {
            if (const auto st = prog.m_Structures->find(target.m_Name);
                st != prog.m_Structures->end()) {
                list = &st->second->m_UserAnnotations;
            } else if (const auto en = prog.m_Enumerations->find(target.m_Name);
                       en != prog.m_Enumerations->end()) {
                list = &en->second->m_UserAnnotations;
            }
        }
        return annotation_lookup(list, ann, method == "Type.has");
    }
    fail("unsupported std::meta call '" + method + "' in const fn", e.m_Span);
    return {};
}

Flow Machine::const_for_statement(const Stmt& st) {
    if (!st.m_ConstFor || !generics || !generics->program) {
        fail("`const for` requires a resolved compile-time program context", st.m_Span);
        return Flow::Normal;
    }
    const Program& prog = *generics->program;
    const auto run_body = [&](Flow& out_flow) -> bool {
        const Flow f = st.m_Body ? statement(*st.m_Body) : Flow::Normal;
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
    if (st.m_ConstFor->m_Kind == Stmt::ConstForInfo::Kind::Variants) {
        const Type target = concrete(st.m_ConstFor->m_TargetType);
        if (!prog.m_Enumerations) {
            fail("`const for` enum target was not resolved", st.m_Span);
            return Flow::Normal;
        }
        const auto en = prog.m_Enumerations->find(target.m_Name);
        if (en == prog.m_Enumerations->end()) {
            fail("`const for` enum target was not resolved", st.m_Span);
            return Flow::Normal;
        }
        const Enumeration* en_ptr = en->second;
        Flow exit_flow = Flow::Normal;
        for (size_t vi = 0; vi < en_ptr->m_Variants.size(); ++vi) {
            if (en_ptr->m_Variants[vi].m_Inactive) {
                continue;
            }
            MetaScope scope;
            scope.kind = MetaScope::Kind::Variant;
            scope.symbol = st.m_Symbol;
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
    if (st.m_ConstFor->m_Kind == Stmt::ConstForInfo::Kind::VariantFields) {
        const MetaScope* parent = find_meta_scope(st.m_ConstFor->m_ParentVariantSymbol);
        if (!parent || parent->kind != MetaScope::Kind::Variant || !parent->enumeration) {
            fail("`v.fields()` requires an enclosing `meta::variants` `const for` loop",
                 st.m_Span);
            return Flow::Normal;
        }
        // Copy parent values before pushing onto `meta_scopes` (push_back may reallocate).
        const Enumeration* parent_enum = parent->enumeration;
        const size_t parent_vi = parent->variant_index;
        const Type parent_target = parent->target_type;
        const auto& fields = parent_enum->m_Variants[parent_vi].m_Fields;
        Flow exit_flow = Flow::Normal;
        for (size_t fi = 0; fi < fields.size(); ++fi) {
            MetaScope scope;
            scope.kind = MetaScope::Kind::VariantField;
            scope.symbol = st.m_Symbol;
            scope.param_name = st.m_ConstFor->m_ParamName;
            scope.target_type = parent_target;
            scope.field_type = fields[fi].m_Type;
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
    if (st.m_ConstFor->m_Kind == Stmt::ConstForInfo::Kind::MethodSig) {
        fail("`m.match_fn*()` cannot run inside a `const fn`", st.m_Span);
        return Flow::Normal;
    }
    const Type target = concrete(st.m_ConstFor->m_TargetType);
    if (!prog.m_Structures) {
        fail("`const for` record target was not resolved", st.m_Span);
        return Flow::Normal;
    }
    const auto found_st = prog.m_Structures->find(target.m_Name);
    if (found_st == prog.m_Structures->end()) {
        fail("`const for` record target was not resolved", st.m_Span);
        return Flow::Normal;
    }
    const Structure* st_ptr = found_st->second;
    if (st.m_ConstFor->m_Kind == Stmt::ConstForInfo::Kind::Methods) {
        const auto methods = meta_collect_methods(prog, *st_ptr, generics->site_module);
        Flow exit_flow = Flow::Normal;
        for (size_t i = 0; i < methods.size(); ++i) {
            MetaScope scope;
            scope.kind = MetaScope::Kind::Method;
            scope.symbol = st.m_Symbol;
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
    for (size_t i = 0; i < st_ptr->m_Fields.size(); ++i) {
        if (!meta_field_visible(*st_ptr, st_ptr->m_Fields[i], generics->site_module)) {
            continue;
        }
        MetaScope scope;
        scope.kind = MetaScope::Kind::StructField;
        scope.symbol = st.m_Symbol;
        scope.param_name = st.m_ConstFor->m_ParamName;
        scope.target_type = target;
        scope.field_type = st_ptr->m_Fields[i].m_Type;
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
