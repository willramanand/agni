#include "sema/CheckerInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <memory>
#include <optional>
#include <set>
#include <ranges>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

// H9.2b (D-C69), L-7 slice 2: true when `t` can be a `load_table` / `resolve_table` table: a
// `reflect c struct` whose fields are all `pub` (std::dylib walks its std::reflect descriptor,
// which lists only pub fields) and each one pointer word (an `extern C fn` pointer, a raw
// pointer or the null-niche optional of either) at its natural place. Else false and `why`
// says which field (E0872 text).
bool Agni::symbol_table_shape(const Program& program, const Type& t, std::string& why) {
    const auto found =
        t.form == Type::Named ? program.structures->find(t.name) : program.structures->end();
    if (found == program.structures->end() || !found->second->c_layout || found->second->c_union ||
        !found->second->reflect) {
        why = "type " + display_diagnostic_type(program, t) +
              " cannot be a symbol table: it must be a `reflect c struct` of `pub` "
              "`extern C fn(..)` pointers and raw pointers";
        return false;
    }
    const auto& structure = *found->second;
    if (structure.fields.empty()) {
        why = "symbol table " + display_diagnostic_type(program, t) + " has no fields to resolve";
        return false;
    }
    // Word i must sit at i * pointer size: a `@layout::packed` cap below one word or a field's
    // `@layout::align` / `@layout::bits` would move it.
    const std::uint64_t word = program.target ? program.target->pointer_bits / 8 : sizeof(void*);
    if (const auto cap = layout::PackedCap(structure.annotations); cap != 0 && cap < word) {
        why = "symbol table " + display_diagnostic_type(program, t) +
              " is packed below one pointer word: its fields would not sit at one pointer each";
        return false;
    }
    for (const auto& field : structure.fields) {
        const Type& type = field.type;
        for (const auto& a : field.annotations) {
            if (a.space == "layout" && (a.name == "align" || a.name == "bits")) {
                why = "field '" + field.name + "' of symbol table " +
                      display_diagnostic_type(program, t) + " carries `@layout::" + a.name +
                      "`: a table field is exactly one pointer word at its natural place";
                return false;
            }
        }
        const bool optional = type.form == Type::Optional && type.element &&
                              (type.element->c_fn_pointer() || type.element->pointer());
        if (!optional && !type.c_fn_pointer() && !type.pointer()) {
            why = "field '" + field.name + "' of symbol table " +
                  display_diagnostic_type(program, t) + " has type " +
                  display_diagnostic_type(program, type) +
                  ": a table holds only `extern C fn(..)` pointers, raw pointers (`T*` / "
                  "`const T*`) and their optionals";
            return false;
        }
        if (!field.public_symbol) {
            why = "field '" + field.name + "' of symbol table " +
                  display_diagnostic_type(program, t) +
                  " is not `pub`: the table is filled from its reflect descriptor, which lists "
                  "only pub fields";
            return false;
        }
    }
    return true;
}
Agni::E Agni::clone_constant_expr(const Expr& e, Span span) {
    auto c = make_expr();
    c->span = span;
    c->type = e.type;
    c->constant = e.constant;
    c->floating_constant = e.floating_constant;
    if (e.constant || e.floating_constant) {
        c->kind = e.kind == Expr::Boolean ? Expr::Boolean
                  : e.floating_constant   ? Expr::Float
                                          : Expr::Integer;
        c->literal = e.literal == Expr::Literal::Char || e.literal == Expr::Literal::Byte
                         ? e.literal
                         : Expr::Literal::Number;
        c->text = e.text;
        return c;
    }
    c->kind = e.kind;
    c->text = e.text;
    if (e.kind == Expr::Variant) {
        c->symbol = e.symbol;
    }
    c->cast_type = e.cast_type;
    c->literal = e.literal;
    c->count = e.count;
    c->tree_depth = e.tree_depth;
    c->rest_defaults = e.rest_defaults;
    c->module_segments = e.module_segments;
    c->type_args = e.type_args;
    c->link_name = e.link_name;
    c->field_names = e.field_names;
    c->field_indices = e.field_indices;
    for (const auto& arg : e.args) {
        c->args.push_back(clone_constant_expr(*arg, span));
    }
    return c;
}
namespace Agni {

namespace {
void record_rule_failure(Checker& checker, Source& source, diagnostic_rules::Rule rule, Span span,
                         std::string message, std::string operation, std::string note,
                         std::string place = {},
                         std::initializer_list<diagnostic_rules::LocalOrigin> origins = {}) {
    auto diagnostic = diagnostic_rules::error(source, rule, span, std::move(message),
                                              std::move(operation), std::move(note));
    auto& facts = *diagnostic.m_Facts;
    facts.m_Place = std::move(place);
    for (const auto& item : origins) {
        if (item.span.m_Start < item.span.m_End && item.span.m_End <= source.m_Text.size()) {
            facts.m_Origin.push_back({item.role, source.Locate(item.span), item.message});
        }
    }
    checker.record_stop(source, std::move(diagnostic));
}
}  // namespace
// L4: the type of `@build::embed(...)`: a shared view of static bytes.
Type embed_bytes_type() {
    return Type::compose(Type::SharedReference, Type::array(Type{"u8"}, Type::unsized));
}
// L4: the type of `@build::embed_dir(...)`: `Slice<(StringView, Slice<u8>)>`.
Type embed_dir_type(Program& program, Unit& unit, Span span) {
    Source* src = ActiveUnitSource(unit);
    if (!src) {
        return {};
    }
    const Type sv = StringViewType(program, *src, span);
    if (HasThreadBail()) {
        return {};
    }
    const Type bytes = embed_bytes_type();
    const Type pair = program.navigating ? Type::tuple({sv, bytes})
                                         : MakeTuple(program, &unit, {sv, bytes}, span);
    if (HasThreadBail()) {
        return {};
    }
    return Type::compose(Type::SharedReference, Type::array(pair, Type::unsized));
}
const Expr* raw_view_pointer_root(const Expr& pointer) {
    const Expr* p = &pointer;
    while (p->kind == Expr::PointerMethod && p->type.pointer() && !p->args.empty() &&
           p->args[0]->type.pointer()) {
        p = p->args[0].get();
    }
    if (p == &pointer || !p->is_place) {
        return nullptr;
    }
    for (const Expr* q = p; q; q = q->kind == Expr::Member ? q->args[0].get() : nullptr) {
        if (q->kind == Expr::Name) {
            return q->symbol >= 0 ? p : nullptr;
        }
        if (q->kind != Expr::Member || q->args.empty()) {
            return nullptr;
        }
    }
    return nullptr;
}
bool thread_marker(const Program& program, const Type& type, ThreadMarker marker) {
    return MarkerType(program, type, marker == ThreadMarker::Share);
}
// R4b b7 (D745): whether place `e` is reached through a shared reference (`self.m` with
// `self: &M`): a `&mut` field read there grants no write access (`&` of `&mut` is shared).
bool through_shared(const Expr& e) {
    for (const Expr* at = &e; at->is_place && !at->args.empty();) {
        if (at->kind == Expr::Dereference) {
            return at->args[0]->type.form == Type::SharedReference;
        }
        if (at->kind != Expr::Member && at->kind != Expr::Index) {
            return false;
        }
        at = at->args[0].get();
    }
    return false;
}
bool is_meta_record(const Program& program, const Type& type) {
    if (type.form == Type::Parameter) {
        if (const auto* params = ActiveTypeParameters(program)) {
            for (const auto& p : *params) {
                if (p.name == type.name && !p.const_type) {
                    return p.record_bound;
                }
            }
        }
        return false;
    }
    if (type.form != Type::Named || !program.structures) {
        return false;
    }
    const auto found = program.structures->find(type.name);
    if (found == program.structures->end()) {
        return false;
    }
    const auto& st = *found->second;
    return !st.c_union && !st.distinct && !st.c_opaque && !st.c_enum && !st.closure;
}
bool is_meta_enum(const Program& program, const Type& type) {
    if (type.form == Type::Parameter) {
        if (const auto* params = ActiveTypeParameters(program)) {
            for (const auto& p : *params) {
                if (p.name == type.name && !p.const_type) {
                    return p.enum_bound;
                }
            }
        }
        return false;
    }
    return program.IsConcreteEnum(type);
}
bool meta_fields_all_opt_in(const Structure& structure) {
    for (const auto& a : structure.annotations) {
        if (a.space == "meta" && a.name == "fields" && a.text && *a.text == "all") {
            return true;
        }
    }
    return false;
}
bool meta_field_visible(const Structure& structure, const Field& field,
                        const std::string& site_module) {
    return field.public_symbol || structure.module_name == site_module ||
           meta_fields_all_opt_in(structure);
}
std::vector<MetaMethodEntry> meta_collect_methods(const Program& program,
                                                  const Structure& structure,
                                                  const std::string& site_module) {
    const Structure& owner = structure.instance_of ? *structure.instance_of : structure;
    std::vector<MetaMethodEntry> out;
    for (size_t ui = 0; ui < program.units.size(); ++ui) {
        const auto& unit_ptr = program.units[ui];
        if (!unit_ptr) {
            continue;
        }
        const std::string& unit_mod = unit_ptr->module.name;
        for (const auto& f : unit_ptr->module.functions) {
            if (!f.method_type || *f.method_type != owner.type) {
                continue;
            }
            if (!f.destructor_target.empty() || f.poisoned || f.instance ||
                f.conformance_statement || f.conformance_qualifier || f.bound_interface ||
                f.dyn_interface || f.async_body || f.builtin || f.c_abi != Function::CAbi::None ||
                f.test || f.bench) {
                continue;
            }
            if (f.generics.size() != f.owner_generics) {
                continue;
            }
            if (!f.public_symbol && unit_mod != site_module) {
                continue;
            }
            const auto dot = f.name.rfind('.');
            std::string short_name = dot == std::string::npos ? f.name : f.name.substr(dot + 1);
            out.push_back({&f, ui, std::move(short_name)});
        }
    }
    return out;
}
bool meta_has_hidden(const Program& program, const Type& type, const std::string& site_module) {
    if (type.form != Type::Named || !program.structures) {
        return false;
    }
    const auto found = program.structures->find(type.name);
    if (found == program.structures->end()) {
        return false;
    }
    for (const auto& field : found->second->fields) {
        if (!meta_field_visible(*found->second, field, site_module)) {
            return true;
        }
    }
    return false;
}
uint64_t meta_field_offset(const Program& program, const Type& type, size_t field_index) {
    lowering::IrTypes types;
    std::set<std::string> open;
    const auto laid = CheckedIrShape(types, program, type, open);
    if (!laid) {
        return 0;
    }
    const auto offset = lowering::FieldOffset(types, *laid, {field_index});
    if (!offset) {
        std::fprintf(stderr, "internal error: %.*s\n",
                     static_cast<int>(types.error().size()), types.error().data());
        std::fflush(stderr);
        std::abort();
    }
    return *offset;
}
std::string const_for_bound_miss(Program& program, const GenericParam& param,
                                 const Type& field_type) {
    const std::string shown = display_diagnostic_type(program, field_type);
    if (param.copy_bound && !field_type.copyable()) {
        return "type " + shown + " does not implement Copy";
    }
    if (param.plain_bound && !PlainType(program, field_type)) {
        return "type " + shown + " does not implement Plain";
    }
    if (param.share_bound && !MarkerType(program, field_type, true)) {
        return "type " + shown + " does not implement Share";
    }
    if (param.transfer_bound && !MarkerType(program, field_type, false)) {
        return "type " + shown + " does not implement Transfer";
    }
    if (param.reload_safe_bound && !MarkerType(program, field_type, MarkerKind::kReloadSafe)) {
        return "type " + shown + " does not implement ReloadSafe";
    }
    if (param.record_bound && !is_meta_record(program, field_type)) {
        return "type " + shown + " does not implement meta::Record";
    }
    if (param.enum_bound && !is_meta_enum(program, field_type)) {
        return "type " + shown + " does not implement meta::Enum";
    }
    if (!param.linear && HoldsLinearParameter(program, field_type)) {
        return "type " + shown + " is linear, which '" + param.name + "' does not admit";
    }
    if (param.owned_bound) {
        const GenericParam* declared = field_type.form == Type::Parameter
                                           ? ScopeTypeParameter(program, field_type)
                                           : nullptr;
        if (!SatisfiesOwned(field_type, declared)) {
            return "type " + shown + " does not implement Owned";
        }
    }
    if (!param.ref && !param.fn_signature && stores_borrow(field_type)) {
        return "type " + shown + " holds a borrow, which '" + param.name +
               "' does not admit (write `<ref " + param.name + ": ...>`)";
    }
    for (size_t j = 0; j < param.interfaces.size(); ++j) {
        const auto* interface = param.interfaces[j].second;
        const auto& written =
            j < param.interface_args.size() ? param.interface_args[j] : std::vector<Type>{};
        if (!SatisfiesBound(program, field_type, interface, written)) {
            return "type " + shown + " does not implement " +
                   BoundDisplay(program, interface, written);
        }
        if (OutputIsSelf(program, interface)) {
            GenericParam one = param;
            one.interfaces = {param.interfaces[j]};
            one.interface_args.clear();
            if (j < param.interface_args.size()) {
                one.interface_args.push_back(param.interface_args[j]);
            }
            const auto output =
                project_associated(program, one, field_type, projection_type(param.type, "Output"));
            if (output.form != Type::Parameter && output != field_type) {
                std::string why = "type " + shown;
                why.append(" has ").append(BoundDisplay(program, interface, written));
                why.append(".Output = ").append(display_diagnostic_type(program, output));
                why.append(" (expected ").append(shown).append(")");
                return why;
            }
        }
    }
    return {};
}

// Expression diagnostics and local hover text can refer to inferred closure
// and operation types even when no generic bound is involved. Keep that
// context here; reflection and annotation values use the plain spelling.
std::string Checker::display_type(const Type& type) const {
    return display_diagnostic_type(program, type);
}
std::string Checker::display(const Type& type) const {
    return DisplayWithAlias(program, type);
}
const std::vector<Module*>& Checker::reexport_homes() {
    if (!cached_reexport_homes_ready_) {
        cached_reexport_homes_.push_back(&module);
        auto add_unique = [&](Module* m) {
            if (std::ranges::find(cached_reexport_homes_, m) == cached_reexport_homes_.end()) {
                cached_reexport_homes_.push_back(m);
            }
        };
        for (const auto& [alias, index] : unit.imports) {
            add_unique(&program.units[index]->module);
            for (const auto& [sym_name, sym] : program.units[index]->imported_symbols) {
                if (sym.reexported) {
                    add_unique(&program.units[sym.unit]->module);
                }
            }
        }
        for (const auto& [sym_name, sym] : unit.imported_symbols) {
            add_unique(&program.units[sym.unit]->module);
        }
        cached_reexport_homes_ready_ = true;
    }
    return cached_reexport_homes_;
}
// D1106: a `pub(pkg)` method whose module belongs to another package than this unit's.
bool Checker::foreign_package_only(const Function& f, const Module& home) const {
    if (!f.package_only) {
        return false;
    }
    const auto* owner = FindDeclaringUnit(program, home);
    return owner && !same_package(*owner, unit);
}

// D1105: a method found in `home` through a module import counts that import as used
// (W0922), though the source may never spell its name.
void Checker::note_import_use(const Module* home) {
    if (auto* ctx = active_body_ctx) {
        if (home && home != &module &&
            std::ranges::find(ctx->implicit_import_uses, home) ==
                ctx->implicit_import_uses.end()) {
            ctx->implicit_import_uses.push_back(home);
        }
        return;
    }
    if (home && home != &module &&
        std::ranges::find(unit.implicit_import_uses, home) == unit.implicit_import_uses.end()) {
        unit.implicit_import_uses.push_back(home);
    }
}
BodySymbols& Checker::Symbols() { return symbols_; }
void Checker::replay_concrete_generic_call(const Function* fn, std::vector<Type> args, Unit* use_unit,
                                  Span call_span) {
    if (!program.navigating && fn && !fn->builtin) {
        concrete_generic_calls.push_back({fn, std::move(args), use_unit, call_span});
    }
}
const std::vector<std::pair<const Function*, std::string>>& Checker::default_self_hits() const {
    return default_self_equated_hits;
}
std::unordered_set<std::string> Checker::default_interface_self_params(const Unit& u,
                                                                     const Function& fn) {
    std::unordered_set<std::string> names;
    for (const auto& iface : u.module.interfaces) {
        for (const auto& req : iface.requirements) {
            if (req.default_template == &fn) {
                for (const auto& gp : iface.generics) {
                    if (gp.default_type && gp.default_type->name == "Self") {
                        names.insert(gp.name);
                    }
                }
                return names;
            }
        }
    }
    return names;
}
bool Checker::default_self_types_match(const Type& a, const Type& b,
                                     const std::unordered_set<std::string>& self_eq_params,
                                     std::vector<std::string>* matched_params) {
    if (self_eq_params.empty()) {
        return false;
    }
    if (a == b) {
        return true;
    }
    if (a.form == Type::Parameter && b.form == Type::Parameter) {
        if (a.name == "Self" && self_eq_params.contains(b.name.str())) {
            if (matched_params) {
                matched_params->push_back(b.name.str());
            }
            return true;
        }
        if (b.name == "Self" && self_eq_params.contains(a.name.str())) {
            if (matched_params) {
                matched_params->push_back(a.name.str());
            }
            return true;
        }
        return false;
    }
    if (a.form != b.form || a.length != b.length) {
        return false;
    }
    if ((a.form == Type::Named || a.form == Type::Parameter) && a.name != b.name) {
        return false;
    }
    if ((a.element != nullptr) != (b.element != nullptr) ||
        (a.element &&
         !default_self_types_match(*a.element, *b.element, self_eq_params, matched_params))) {
        return false;
    }
    if ((a.error != nullptr) != (b.error != nullptr) ||
        (a.error &&
         !default_self_types_match(*a.error, *b.error, self_eq_params, matched_params))) {
        return false;
    }
    if ((a.args != nullptr) != (b.args != nullptr)) {
        return false;
    }
    if (a.args) {
        if (a.args->size() != b.args->size()) {
            return false;
        }
        for (size_t i = 0; i < a.args->size(); ++i) {
            if (!default_self_types_match((*a.args)[i].type, (*b.args)[i].type, self_eq_params,
                                          matched_params)) {
                return false;
            }
        }
    }
    if ((a.params != nullptr) != (b.params != nullptr)) {
        return false;
    }
    if (a.params) {
        if (a.params->size() != b.params->size()) {
            return false;
        }
        for (size_t i = 0; i < a.params->size(); ++i) {
            if (!default_self_types_match((*a.params)[i], (*b.params)[i], self_eq_params,
                                          matched_params)) {
                return false;
            }
        }
    }
    return true;
}
bool Checker::match_default_self_types(const Type& a, const Type& b) {
    if (default_self_eq_params.empty()) {
        return false;
    }
    std::vector<std::string> matched;
    if (!default_self_types_match(a, b, default_self_eq_params, &matched)) {
        return false;
    }
    if (current_function) {
        for (auto& pname : matched) {
            default_self_equated_hits.emplace_back(current_function, std::move(pname));
        }
    }
    return true;
}
bool Checker::is_self_record_ok(const Type& t) {
    if (current_function && current_function->default_body_template &&
        t.form == Type::Parameter && t.name == "Self") {
        const_cast<Function*>(current_function)->default_needs_record = true;
        return true;
    }
    return false;
}
bool Checker::is_self_enum_ok(const Type& t) {
    if (current_function && current_function->default_body_template &&
        t.form == Type::Parameter && t.name == "Self") {
        const_cast<Function*>(current_function)->default_needs_enum = true;
        return true;
    }
    return false;
}
// The `extern C let / var` binding id at the root of place `e`, or -1.
int Checker::foreign_root(const Expr& e) const {
    const Expr* root = &e;
    while ((root->kind == Expr::Member || root->kind == Expr::Index) &&
           !root->args[0]->type.reference()) {
        root = root->args[0].get();
    }
    return root->kind == Expr::Name && symbols_.IsForeign(root->symbol) ? root->symbol
                                                                              : -1;
}
// H7.4: E0802 for a `@codegen::target_feature` name the target's table lacks.
void Checker::target_feature_declaration(const Function& f) {
    for (const auto& a : f.annotations) {
        if (a.space != "codegen" || a.name != "target_feature" || !a.text) {
            continue;
        }
        std::vector<std::string> names{*a.text};
        names.insert(names.end(), a.more_texts.begin(), a.more_texts.end());
        for (const auto& name : names) {
            if (!known_target_feature(*program.target, name)) {
                fail_nonthrowing(s, "E0802",
                                 "@codegen::target_feature: unknown feature '" + name +
                                     "' for target " + std::string(program.target->name) +
                                     " (names are LLVM's: `avx2`, `fma`, `neon`, ..)",
                                 a.span);
                return;
            }
        }
    }
    // A method meeting an interface requirement is reachable through `&dyn I` and bound
    // generics, whose calls name the requirement (no features): no guard could see it.
    // Refused like Rust's safe trait methods; the method calls a feature fn in a guard.
    const bool meets =
        f.conformance_statement || f.conformance_qualifier || !f.also_implements.empty() ||
        std::ranges::any_of(program.conformance_methods,
                            [&](const auto& entry) { return entry.second.first == &f; });
    if (meets) {
        fail_nonthrowing(
            s, "E0851",
            "@codegen::target_feature on '" + f.name +
                "', which meets an interface requirement: `&dyn` and bound-generic "
                "calls cannot be guarded; note: keep the method plain and call a "
                "@codegen::target_feature fn from it inside an `arch::has_feature` guard",
            f.span);
        return;
    }
    // A Simd over 16 bytes travels in YMM / ZMM registers only with the callee's features,
    // so a caller without them passes it differently (crash). Refused until the Agni ABI
    // passes it by hidden pointer (D-H7.3, hardening-debt H7.3 abi row).
    const auto wide = [](const Type& t) { return t.simd() && simd_layout(t).size > 16; };
    bool refused = wide(f.result);
    for (const auto& p : f.parameters) {
        refused = refused || wide(p.type);
    }
    if (refused) {
        fail_nonthrowing(s, "E0901",
                         "a @codegen::target_feature fn cannot take or return a Simd over 16 bytes "
                         "by value yet; note: pass a slice or a "
                         "reference, or split into 16-byte vectors",
                         f.span);
        return;
    }
}
// H7.4: E0851 unless every feature `f` needs is enabled here: an `unsafe { }` block, the
// enclosing fn's own features (with what they imply), a has_feature guard, or the profile.
std::vector<std::string> Checker::enabled_target_features() const {
    std::vector<std::string> have;
    if (current_function) {
        have = target_feature_closure(*program.target, current_function->target_features);
        const auto inherited = target_feature_closure(
            *program.target, current_function->inherited_target_features);
        have.insert(have.end(), inherited.begin(), inherited.end());
    }
    for (const auto& guard : feature_guards) {
        const auto closure = target_feature_closure(*program.target, guard);
        have.insert(have.end(), closure.begin(), closure.end());
    }
    return have;
}
// H7.4 slice 2: a closure literal checked here inherits what this context enables. Sound
// only because its body is checked right here at the literal (not when called), inside the
// same guards, so the set it records is the one the body was checked under.
void Checker::inherit_target_features(Function& closure) const {
    if (closure.closure) {
        closure.inherited_target_features = enabled_target_features();
    }
}
void Checker::target_feature_use(const Function& f, Span span, std::string_view use) {
    target_feature_need(f.target_features, f.name, span, use);
}
// H7.5: the E0851 rule for `features` (a fn's own list or a vendor intrinsic's tag).
void Checker::target_feature_need(const std::vector<std::string>& features, const std::string& callee,
                         Span span, std::string_view use) {
    if (features.empty() || unsafe_depth > 0) {
        return;
    }
    const auto have = enabled_target_features();
    std::string missing;
    for (const auto& name : features) {
        if (std::ranges::find(have, name) == have.end() &&
            !program.build.target_feature(name)) {
            missing += (missing.empty() ? "" : ", ") + name;
        }
    }
    if (missing.empty()) {
        return;
    }
    std::string guard;
    for (const auto& name : features) {
        guard += (guard.empty() ? "arch::has_feature(\"" : " && arch::has_feature(\"") + name +
                 "\")";
    }
    fail_nonthrowing(
        s, "E0851",
        std::string(use) + " '" + callee + "' needs target features not enabled here (" +
            missing + "); note: guard it with `if (" + guard +
            ") { .. }`, call it from a fn with @codegen::target_feature of a superset, "
            "raise the profile's `cpu` / `features`, or assert CPU support in "
            "`unsafe { }`",
        span);
    return;
}
// H7.4: the literal names a has_feature `&&` chain proves (empty when it is no such chain).
void Checker::feature_guard_names(const Expr& e, std::vector<std::string>& names) {
    if (e.kind == Expr::Binary && e.text == "&&" && e.args.size() == 2) {
        feature_guard_names(*e.args[0], names);
        feature_guard_names(*e.args[1], names);
    } else if (e.kind == Expr::PointerMethod && e.text == "arch.has_feature") {
        names.push_back(e.args[0]->text);
    }
}
// H7.4 slice 2: the names a false condition proves: `!chain` gives the chain's names, and
// `a || b` false makes both false (their names joined). Anything else proves nothing.
void Checker::feature_exit_names(const Expr& e, std::vector<std::string>& names) {
    if (e.kind == Expr::Binary && e.text == "||" && e.args.size() == 2) {
        feature_exit_names(*e.args[0], names);
        feature_exit_names(*e.args[1], names);
    } else if (e.kind == Expr::Unary && e.text == "!" && e.args.size() == 1) {
        feature_guard_names(*e.args[0], names);
    }
}
std::optional<Checker::VendorRow> Checker::vendor_row(const Expr& e) {
    if (!program.check_index || e.kind != Expr::Call || e.type_args || scopes.HasLocalRoot(e.text) ||
        functions.contains(e.text)) {
        return {};
    }
    const auto selected = FindModuleMember(program, unit, e.text);
    if (!selected || selected->second.find('.') != std::string::npos) {
        return {};
    }
    for (size_t i = 0; i < arch_modules.size(); ++i) {
        if (program.check_index->Declarations().ArchOwner(i) != selected->first) {
            continue;
        }
        // An actual function in an edited module is an ordinary declaration.
        for (const auto& f : selected->first->functions) {
            if (f.name == selected->second) {
                return {};
            }
        }
        if (const auto* row = find_arch_intrinsic(arch_modules[i].arch, selected->second)) {
            return VendorRow{*selected->first, *row};
        }
    }
    return {};
}
// A row's Agni spelling (`M128`, `const f32*`, `u32`, NEON `f32x4`) as a type.
Type Checker::vendor_type(const Module& owner, std::string_view spelled, Span span) {
    bool is_const = false;
    if (spelled.starts_with("const ")) {
        is_const = true;
        spelled.remove_prefix(6);
    }
    const bool pointer = spelled.ends_with('*');
    if (pointer) {
        spelled.remove_suffix(1);
    }
    Type t{std::string(spelled)};
    if (spelled.starts_with('M')) {
        const auto spec = std::find_if(arch_vectors.begin(), arch_vectors.end(),
                                       [&](const auto& v) { return v.name == spelled; });
        const auto decl = std::find_if(owner.structures.begin(), owner.structures.end(),
                                       [&](const auto& d) { return d.name == spelled; });
        const auto repr =
            spec == arch_vectors.end() ? std::nullopt : SimdAlias(std::string(spec->repr));
        if (!repr || decl == owner.structures.end() || !decl->public_symbol ||
            !decl->distinct || decl->poisoned || decl->fields.size() != 1 ||
            decl->fields.front().type !=
                Type::simd_of(canonical_type(repr->first), repr->second)) {
            fail_nonthrowing(s, "E0801",
                             "missing or invalid shipped vendor vector '" + std::string(spelled) +
                                 "'",
                             span);
            return Type{};
        }
        t = decl->type;
    } else if (const auto alias = SimdAlias(std::string(spelled))) {
        t = Type::simd_of(canonical_type(alias->first), alias->second); // D-C394
    }
    return pointer ? Type::compose(is_const ? Type::ConstPointer : Type::Pointer, t) : t;
}
// H7.5 slice 4 (D-C395): an immediate operand (`_mm_shuffle_ps(a, b, 0x1B)`, NEON
// `vgetq_lane_s32(v, 3)`) is a constant expression of a value clang accepts, else E0852;
// lowering bakes it into a per-value thunk.
void Checker::vendor_immediate(const ArchIntrinsic& row, const std::string& name, size_t index,
                      const Expr& arg) {
    const bool known =
        arg.constant && *arg.constant >= -(Wide(1) << 40) && *arg.constant <= (Wide(1) << 40);
    if (known && arch_immediate_body(row, static_cast<long long>(*arg.constant))) {
        return;
    }
    fail_nonthrowing(s, "E0852",
                     name + " argument " + std::to_string(index + 1) + " is an immediate: " +
                         (arg.constant ? std::string("this value is not accepted")
                                       : std::string("it must be a constant expression")) +
                         " (accepted: " + arch_immediate_values(row) + ")",
                     arg.span);
    return;
}
bool Checker::vendor_intrinsic(E& e) {
    const auto selected = vendor_row(*e);
    if (!selected) {
        return false;
    }
    const auto* row = &selected->row;
    const std::string arch(row->arch); // the vendor module, set per table
    const std::string name = arch + "::" + std::string(row->name);
    if (std::string_view{program.target->arch} != arch) {
        fail_nonthrowing(s, "E0802",
                         "std::arch::" + name + " needs " +
                             (arch == "x86_64" ? "an x86-64" : "an AArch64") +
                             " target (this is " + std::string(program.target->name) +
                             "); note: guard the module use with "
                             "a target condition",
                         e->span);
        return true;
    }

    const auto params = split_arch_list(row->params);
    if (e->args.size() != params.size()) {
        fail_nonthrowing(s, "E0127",
                         name + " takes " + std::to_string(params.size()) + " argument(s) (" +
                             std::string(row->params) + ")",
                         e->span);
        return true;
    }
    bool pointer_taking = false;
    for (size_t i = 0; i < e->args.size() && i < params.size(); ++i) {
        const Type want = vendor_type(selected->owner, params[i], e->span);
        if (aborted()) {
            return true;
        }
        pointer_taking = pointer_taking || want.pointer();
        expression(e->args[i], want);
        if (aborted()) {
            return true;
        }
        if (static_cast<int>(i) == row->imm) {
            vendor_immediate(*row, name, i, *e->args[i]);
            if (aborted()) {
                return true;
            }
        }
    }
    if (pointer_taking && unsafe_depth == 0) {
        record_rule_failure(
            *this, s, diagnostic_rules::missing_unsafe, e->span,
            "call to pointer-taking vendor intrinsic '" + name +
                "' requires an `unsafe { }` block (the pointer must cover the bytes it "
                "reads or writes)",
            "unsafe-operation",
            "Verify the operation's safety requirements before introducing an unsafe block.");
        return true;
    }
    std::vector<std::string> features;
    for (const auto feature : split_arch_list(row->features)) {
        features.emplace_back(feature);
    }
    target_feature_need(features, name, e->span, "call to");
    if (aborted()) {
        return true;
    }
    const Type result_type = vendor_type(selected->owner, row->result, e->span);
    if (aborted()) {
        return true;
    }
    e->kind = Expr::PointerMethod;
    e->text = "arch.vendor." + std::string(row->name);
    e->type = result_type;
    e->is_place = false;
    return true;
}
// H7.8 (D-H7.11): `fast::sin(x)` through `std::math::fast`, a compiler builtin
// over `f32` / `Simd<f32, N>` (lowering/math_fast.cpp: inline polynomial IR, plain IEEE
// mul / add, no FMA, so a lane equals the scalar result bit for bit).
const FastMathRole* Checker::fast_math_role(const Expr& e) {
    const auto* fast_owner = program.check_index
                                 ? program.check_index->Declarations().FastMathOwner()
                                 : nullptr;
    if (!fast_owner || e.kind != Expr::Call || e.type_args || scopes.HasLocalRoot(e.text) ||
        functions.contains(e.text)) {
        return nullptr;
    }
    const auto selected = FindModuleMember(program, unit, e.text);
    if (!selected || selected->first != fast_owner) {
        return nullptr;
    }
    // A declaration in an editor overlay takes precedence over the table.
    for (const auto& f : selected->first->functions) {
        if (f.name == selected->second) {
            return nullptr;
        }
    }
    const auto row = std::ranges::find(k_FastMathRoles, selected->second, &FastMathRole::m_Name);
    return row == k_FastMathRoles.end() ? nullptr : &*row;
}
bool Checker::fast_math_operand(const Type& t) {
    return t == Type{"f32"} || (t.simd() && *t.element == Type{"f32"});
}
// The operand type a fast call works in: the first argument's Simd<f32, N> hint, else f32
// (an unsuffixed literal is f32 here).
Type Checker::fast_math_type(const E& e) {
    if (!e->args.empty()) {
        const auto h = hint(e->args[0]);
        if (aborted()) {
            return Type{"f32"};
        }
        if (h && fast_math_operand(simd_receiver(*h))) {
            return simd_receiver(*h);
        }
    }
    return Type{"f32"};
}
bool Checker::fast_math_call(E& e) {
    const auto* row = fast_math_role(*e);
    if (!row) {
        return false;
    }
    const size_t arity = row->m_Arity;
    const std::string op(row->m_Name);
    const Type t = fast_math_type(e);
    if (aborted()) {
        return true;
    }
    if (e->args.size() != arity) {
        fail_nonthrowing(s, "E0127",
                         "fast::" + op + " takes " + (arity == 1 ? "one" : "two") +
                             " f32 / Simd<f32, N> argument" + (arity == 1 ? "" : "s of one type"),
                         e->span);
        return true;
    }
    for (auto& arg : e->args) {
        expression(arg, t);
        if (aborted()) {
            return true;
        }
        dereference(arg);
        if (aborted()) {
            return true;
        }
        if (!fast_math_operand(arg->type) || !(arg->type == t)) {
            fail_nonthrowing(s, "E0102",
                             "fast::" + op + " expects " + display_type(t) +
                                 " (f32 or Simd<f32, N>), found " + display_type(arg->type),
                             arg->span);
            return true;
        }
    }
    const Type result_type = op == "sin_cos" ? MakeTuple(program, &unit, {t, t}, e->span) : t;
    if (aborted()) {
        return true;
    }
    e->kind = Expr::PointerMethod;
    e->type = result_type;
    e->cast_type = t;
    e->is_place = false;
    e->text = "fast." + op;
    return true;
}
// H7.4 (spec 15 SIMD rule 8): `arch::has_feature("name")`, a literal name the target's table
// knows (E0802); lowering folds profile features and reads the detected word otherwise.
void Checker::has_feature_call(E& e) {
    const bool wrong_count = e->type_args || e->args.size() != 1;
    if (wrong_count || e->args[0]->kind != Expr::Integer ||
        e->args[0]->literal != Expr::Literal::Text) {
        fail_nonthrowing(s, wrong_count ? "E0127" : "E0102",
                         "arch::has_feature takes one feature name text literal "
                         "(`arch::has_feature(\"avx2\")`)",
                         e->span);
        return;
    }
    const auto& name = e->args[0]->text;
    if (!known_target_feature(*program.target, name)) {
        fail_nonthrowing(s, "E0802",
                         "arch::has_feature: unknown feature '" + name + "' for target " +
                             std::string(program.target->name) +
                             " (names are LLVM's: `avx2`, `fma`, `neon`, ..)",
                         e->args[0]->span);
        return;
    }
    // A name the profile lacks and the runtime cannot detect would fold to false: refuse.
    if (!program.build.target_feature(name) && runtime_feature_bit(*program.target, name) < 0) {
        fail_nonthrowing(
            s, "E0802",
            "arch::has_feature: feature '" + name + "' cannot be detected at run time on " +
                std::string(program.target->name) +
                "; note: enable it in the profile's `cpu` / `features` instead",
            e->args[0]->span);
        return;
    }
    const Type sv = StringViewType(program, s, e->span);
    if (aborted()) {
        return;
    }
    expression(e->args[0], sv);
    if (aborted()) {
        return;
    }
    e->kind = Expr::PointerMethod;
    e->text = "arch.has_feature";
    e->type = Type{"bool"};
    e->is_place = false;
}
// D667: `let r = *p` copies the pointee out with no loan, like `p.read()` (D665): a value
// read of a raw-rooted place whose type holds a borrow is E0102; `&*p` (D662) and writes
// stay places. Generic instances re-check through `raw_value_read`.
void Checker::raw_value_check(Expr& e) {
    if (place_operands.contains(&e)) {
        return;
    }
    const Expr* root = &e;
    while ((root->kind == Expr::Member || root->kind == Expr::Index) &&
           !root->args[0]->type.reference()) {
        root = root->args[0].get();
    }
    if (root->kind != Expr::Dereference || !root->args[0]->type.pointer()) {
        return;
    }
    e.raw_value_read = true;
    if (stores_borrow(e.type)) {
        fail_nonthrowing(s, "E0102",
                         "`*p` copies `" + display_type(e.type) +
                             "` out of raw memory with no lifetime; a pointee holding a borrow "
                             "cannot be read by value; reborrow a field with `&(*p).f` instead",
                         e.span);
        return;
    }
}
// D110: `move local.f..` of a field that needs cleanup -> record its path for lowering's
// per-field drop flags. Whether the move is allowed is the borrow checker's call. In a
// generic fn a field of a parameter type may need cleanup in some instance: record it too
// (instances copy the paths; a flag whose field needs no cleanup there is never read).
void Checker::record_partial_move(const Expr& moved) {
    if (!current_function || moved.kind != Expr::Member ||
        !(moved.type.needs_cleanup() || TypeMentionsParameter(moved.type))) {
        return;
    }
    std::vector<size_t> path;
    const Expr* at = &moved;
    for (; at->kind == Expr::Member; at = at->args[0].get()) {
        path.push_back(at->field_indices[0]);
    }
    if (at->kind != Expr::Name && at->kind != Expr::Temporary) {
        return;
    }
    if (at->symbol < 0 || !at->link_name.Empty()) {
        return;
    }
    std::reverse(path.begin(), path.end());
    auto& moves = current_function->partial_moves;
    std::pair<int, std::vector<size_t>> entry{at->symbol, std::move(path)};
    auto place = std::lower_bound(moves.begin(), moves.end(), entry);
    if (place == moves.end() || *place != entry) {
        moves.insert(place, std::move(entry));
    }
}
Enumeration* Checker::enum_named(const std::string& name, Span span,
                        std::shared_ptr<const TypeArguments> args) {
    Module* target = &module;
    auto member = name;
    if (auto selected = FindModuleMember(program, unit, name)) {
        target = selected->first;
        member = selected->second;
    } else if (name.find('.') != std::string::npos) {
        return nullptr;
    }
    if (FindAlias(*target, member)) {
        // `Alias.variant` qualifies through the alias like any other type use; a generic
        // alias takes the path's args (`OptA<u8>.some`, D477).
        Type written{name};
        written.args = std::move(args);
        auto type = ResolveType(program, unit, written, span);
        if (aborted()) {
            return nullptr;
        }
        auto aliased = program.enumerations->find(type.name);
        return aliased == program.enumerations->end() ? nullptr : aliased->second;
    }
    auto found = program.enumerations->find(target->name + '.' + member);
    if (found == program.enumerations->end()) {
        return nullptr;
    }
    if (target != &module && !found->second->public_symbol) {
        record_stop(s, diagnostic_rules::with_subject(
                           s, "E0111", "enum '" + name + "' is private to module " + target->name,
                           span,
                           PrivateDeclaration{target->name, found->second->name,
                                              found->second->span}));
        return nullptr;
    }
    RequireVisibleMember(program, unit, *target, member, name, span);
    if (aborted()) {
        return nullptr;
    }
    if (found->second->poisoned) {
        record_poisoned();
        return nullptr;
    }
    return found->second;
}
std::optional<std::pair<Enumeration*, size_t>> Checker::variant_named(const std::string& name, Span span,
                                                             ExpectedType expected,
                                                             const Expr* path) {
    auto dot = name.find_last_of('.');
    if (dot == std::string::npos) {
        return {};
    }
    Enumeration* enumeration = nullptr;
    if (dot == 0) {
        if (expected && expected->traits && expected->traits->enumeration) {
            enumeration = program.enumerations->at(expected->name);
        }
        if (!enumeration) {
            fail_nonthrowing(s, "E0102",
                             "a contextual enum variant requires an expected enum type", span);
            return std::nullopt;
        }
    } else {
        enumeration = enum_named(name.substr(0, dot), span,
                                 path && path->type_args_on_type ? path->type_args : nullptr);
        if (aborted()) {
            return std::nullopt;
        }
    }
    if (!enumeration) {
        return {};
    }
    if (!enumeration->generics.empty()) {
        // R4c c5 (D472): `Opt<u8>.some` names the instance; a bare `Opt.some` takes the
        // expected instance of the template (a let annotation, parameter, match scrutinee).
        if (path && path->type_args && path->type_args_on_type) {
            Type written{name.substr(0, dot)};
            written.args = path->type_args;
            auto instance = ResolveType(program, unit, written, span);
            if (aborted()) {
                return std::nullopt;
            }
            enumeration = program.enumerations->at(instance.name);
        } else if (auto e = expected ? program.enumerations->find(expected->name)
                                     : program.enumerations->end();
                   e != program.enumerations->end() && e->second->instance_of == enumeration) {
            enumeration = e->second;
        } else {
            fail_nonthrowing(s, "E0102",
                             "generic enum '" + name.substr(0, dot) +
                                 "' needs type arguments here: write " + name.substr(0, dot) +
                                 "<..>." + name.substr(dot + 1) + " or give an expected type",
                             span);
            return std::nullopt;
        }
    }
    auto tag = name.substr(dot + 1);
    for (size_t i = 0; i < enumeration->variants.size(); ++i) {
        const auto& variant = enumeration->variants[i];
        if (variant.name == tag && variant.inactive) {
            // H5.4b (D-H5.11): unresolved in this configuration; say what activates it.
            std::string message = "enum variant '";
            message.append(tag).append("' is inactive in this configuration (needs");
            for (const auto& condition : variant.target_conditions) {
                message.append(" ").append(TargetAnnotationText(condition));
            }
            message.append(")");
            fail_nonthrowing(s, "E0100", message, span);
            return std::nullopt;
        }
        if (variant.name == tag) {
            return std::pair{enumeration, i};
        }
    }
    ProbeVariant(program, unit, *enumeration, tag);
    fail_nonthrowing(s, "E0100", "unknown enum variant '" + tag + "'", span);
    return std::nullopt;
}
std::pair<const Field*, size_t> Checker::variant_field(const Enumeration& enumeration, size_t variant,
                                              const std::string& name, Span span) {
    const auto& fields = enumeration.variants[variant].fields;
    for (size_t i = 0; i < fields.size(); ++i) {
        if (fields[i].name == name) {
            if (!fields[i].public_symbol && enumeration.module_name != module.name) {
                fail_nonthrowing(s, "E0111", "enum payload field '" + name + "' is private", span);
                return {nullptr, 0};
            }
            return {&fields[i], i};
        }
    }
    fail_nonthrowing(s, "E0100", "unknown enum payload field '" + name + "'", span);
    return {nullptr, 0};
}
std::vector<MatchArm::FieldTest::Range>
Checker::validate_subpattern_values(const Type& type, std::vector<MatchValuePattern>& values) {
    if (!type.integer() && !type.character()) {
        fail_nonthrowing(s, "E0102",
                         "literal and range patterns need an integer or char, found " +
                             display_type(type),
                         values.front().span);
        return {};
    }
    std::vector<MatchArm::FieldTest::Range> ranges;
    ranges.reserve(values.size());
    for (auto& pattern : values) {
        auto bound = [&](E& value) -> Wide {
            expression(value, type);
            if (aborted()) {
                return Wide{0};
            }
            const Wide c = PatternConstant(program, s, type, *value);
            if (aborted()) {
                return Wide{0};
            }
            return c;
        };
        const Wide low = bound(pattern.low);
        if (aborted()) {
            return {};
        }
        const Wide high = pattern.high ? bound(pattern.high) : low;
        if (aborted()) {
            return {};
        }
        auto range = SubpatternRange(s, pattern, low, high);
        if (aborted()) {
            return {};
        }
        ranges.push_back(std::move(range));
    }
    return ranges;
}

}  // namespace Agni
