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
        t.m_Form == Type::Form::Named ? program.m_Structures->find(t.m_Name) : program.m_Structures->end();
    if (found == program.m_Structures->end() || !found->second->m_CLayout || found->second->m_CUnion ||
        !found->second->m_Reflect) {
        why = "type " + DisplayDiagnosticType(program, t) +
              " cannot be a symbol table: it must be a `reflect c struct` of `pub` "
              "`extern C fn(..)` pointers and raw pointers";
        return false;
    }
    const auto& structure = *found->second;
    if (structure.m_Fields.empty()) {
        why = "symbol table " + DisplayDiagnosticType(program, t) + " has no fields to resolve";
        return false;
    }
    // Word i must sit at i * pointer size: a `@layout::packed` cap below one word or a field's
    // `@layout::align` / `@layout::bits` would move it.
    const std::uint64_t word = program.m_Target ? program.m_Target->pointer_bits / 8 : sizeof(void*);
    if (const auto cap = layout::PackedCap(structure.m_Annotations); cap != 0 && cap < word) {
        why = "symbol table " + DisplayDiagnosticType(program, t) +
              " is packed below one pointer word: its fields would not sit at one pointer each";
        return false;
    }
    for (const auto& field : structure.m_Fields) {
        const Type& type = field.m_Type;
        for (const auto& a : field.m_Annotations) {
            if (a.m_Space == "layout" && (a.m_Name == "align" || a.m_Name == "bits")) {
                why = "field '" + field.m_Name + "' of symbol table " +
                      DisplayDiagnosticType(program, t) + " carries `@layout::" + a.m_Name +
                      "`: a table field is exactly one pointer word at its natural place";
                return false;
            }
        }
        const bool optional = type.m_Form == Type::Form::Optional && type.m_Element &&
                              (type.m_Element->CFnPointer() || type.m_Element->Pointer());
        if (!optional && !type.CFnPointer() && !type.Pointer()) {
            why = "field '" + field.m_Name + "' of symbol table " +
                  DisplayDiagnosticType(program, t) + " has type " +
                  DisplayDiagnosticType(program, type) +
                  ": a table holds only `extern C fn(..)` pointers, raw pointers (`T*` / "
                  "`const T*`) and their optionals";
            return false;
        }
        if (!field.m_PublicSymbol) {
            why = "field '" + field.m_Name + "' of symbol table " +
                  DisplayDiagnosticType(program, t) +
                  " is not `pub`: the table is filled from its reflect descriptor, which lists "
                  "only pub fields";
            return false;
        }
    }
    return true;
}
Agni::E Agni::clone_constant_expr(const Expr& e, Span span) {
    auto c = MakeExpr();
    c->m_Span = span;
    c->m_Type = e.m_Type;
    c->m_Constant = e.m_Constant;
    c->m_FloatingConstant = e.m_FloatingConstant;
    if (e.m_Constant || e.m_FloatingConstant) {
        c->m_Kind = e.m_Kind == Expr::Kind::Boolean ? Expr::Kind::Boolean
                  : e.m_FloatingConstant   ? Expr::Kind::Float
                                          : Expr::Kind::Integer;
        c->m_Literal = e.m_Literal == Expr::Literal::Char || e.m_Literal == Expr::Literal::Byte
                         ? e.m_Literal
                         : Expr::Literal::Number;
        c->m_Text = e.m_Text;
        return c;
    }
    c->m_Kind = e.m_Kind;
    c->m_Text = e.m_Text;
    if (e.m_Kind == Expr::Kind::Variant) {
        c->m_Symbol = e.m_Symbol;
    }
    c->m_CastType = e.m_CastType;
    c->m_Literal = e.m_Literal;
    c->m_Count = e.m_Count;
    c->m_TreeDepth = e.m_TreeDepth;
    c->m_RestDefaults = e.m_RestDefaults;
    c->m_ModuleSegments = e.m_ModuleSegments;
    c->m_TypeArgs = e.m_TypeArgs;
    c->m_LinkName = e.m_LinkName;
    c->m_FieldNames = e.m_FieldNames;
    c->m_FieldIndices = e.m_FieldIndices;
    for (const auto& arg : e.m_Args) {
        c->m_Args.push_back(clone_constant_expr(*arg, span));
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
    return Type::Compose(Type::Form::SharedReference, Type::Array(Type{"u8"}, Type::k_Unsized));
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
    const Type pair = program.m_Navigating ? Type::Tuple({sv, bytes})
                                         : MakeTuple(program, &unit, {sv, bytes}, span);
    if (HasThreadBail()) {
        return {};
    }
    return Type::Compose(Type::Form::SharedReference, Type::Array(pair, Type::k_Unsized));
}
const Expr* RawViewPointerRoot(const Expr& pointer) {
    const Expr* p = &pointer;
    while (p->m_Kind == Expr::Kind::PointerMethod && p->m_Type.Pointer() && !p->m_Args.empty() &&
           p->m_Args[0]->m_Type.Pointer()) {
        p = p->m_Args[0].Get();
    }
    if (p == &pointer || !p->m_IsPlace) {
        return nullptr;
    }
    for (const Expr* q = p; q; q = q->m_Kind == Expr::Kind::Member ? q->m_Args[0].Get() : nullptr) {
        if (q->m_Kind == Expr::Kind::Name) {
            return q->m_Symbol >= 0 ? p : nullptr;
        }
        if (q->m_Kind != Expr::Kind::Member || q->m_Args.empty()) {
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
    for (const Expr* at = &e; at->m_IsPlace && !at->m_Args.empty();) {
        if (at->m_Kind == Expr::Kind::Dereference) {
            return at->m_Args[0]->m_Type.m_Form == Type::Form::SharedReference;
        }
        if (at->m_Kind != Expr::Kind::Member && at->m_Kind != Expr::Kind::Index) {
            return false;
        }
        at = at->m_Args[0].Get();
    }
    return false;
}
bool is_meta_record(const Program& program, const Type& type) {
    if (type.m_Form == Type::Form::Parameter) {
        if (const auto* params = ActiveTypeParameters(program)) {
            for (const auto& p : *params) {
                if (p.m_Name == type.m_Name && !p.m_ConstType) {
                    return p.m_RecordBound;
                }
            }
        }
        return false;
    }
    if (type.m_Form != Type::Form::Named || !program.m_Structures) {
        return false;
    }
    const auto found = program.m_Structures->find(type.m_Name);
    if (found == program.m_Structures->end()) {
        return false;
    }
    const auto& st = *found->second;
    return !st.m_CUnion && !st.m_Distinct && !st.m_COpaque && !st.m_CEnum && !st.m_Closure;
}
bool is_meta_enum(const Program& program, const Type& type) {
    if (type.m_Form == Type::Form::Parameter) {
        if (const auto* params = ActiveTypeParameters(program)) {
            for (const auto& p : *params) {
                if (p.m_Name == type.m_Name && !p.m_ConstType) {
                    return p.m_EnumBound;
                }
            }
        }
        return false;
    }
    return program.IsConcreteEnum(type);
}
bool meta_fields_all_opt_in(const Structure& structure) {
    for (const auto& a : structure.m_Annotations) {
        if (a.m_Space == "meta" && a.m_Name == "fields" && a.m_Text && *a.m_Text == "all") {
            return true;
        }
    }
    return false;
}
bool meta_field_visible(const Structure& structure, const Field& field,
                        const std::string& site_module) {
    return field.m_PublicSymbol || structure.m_ModuleName == site_module ||
           meta_fields_all_opt_in(structure);
}
std::vector<MetaMethodEntry> meta_collect_methods(const Program& program,
                                                  const Structure& structure,
                                                  const std::string& site_module) {
    const Structure& owner = structure.m_InstanceOf ? *structure.m_InstanceOf : structure;
    std::vector<MetaMethodEntry> out;
    for (size_t ui = 0; ui < program.m_Units.size(); ++ui) {
        const auto& unit_ptr = program.m_Units[ui];
        if (!unit_ptr) {
            continue;
        }
        const std::string& unit_mod = unit_ptr->m_Module.m_Name;
        for (const auto& f : unit_ptr->m_Module.m_Functions) {
            if (!f.m_MethodType || *f.m_MethodType != owner.m_Type) {
                continue;
            }
            if (!f.m_DestructorTarget.empty() || f.m_Poisoned || f.m_Instance ||
                f.m_ConformanceStatement || f.m_ConformanceQualifier || f.m_BoundInterface ||
                f.m_DynInterface || f.m_AsyncBody || f.m_Builtin || f.m_CAbi != Function::CAbi::None ||
                f.m_Test || f.m_Bench) {
                continue;
            }
            if (f.m_Generics.size() != f.m_OwnerGenerics) {
                continue;
            }
            if (!f.m_PublicSymbol && unit_mod != site_module) {
                continue;
            }
            const auto dot = f.m_Name.rfind('.');
            std::string short_name = dot == std::string::npos ? f.m_Name : f.m_Name.substr(dot + 1);
            out.push_back({&f, ui, std::move(short_name)});
        }
    }
    return out;
}
bool meta_has_hidden(const Program& program, const Type& type, const std::string& site_module) {
    if (type.m_Form != Type::Form::Named || !program.m_Structures) {
        return false;
    }
    const auto found = program.m_Structures->find(type.m_Name);
    if (found == program.m_Structures->end()) {
        return false;
    }
    for (const auto& field : found->second->m_Fields) {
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
    const std::string shown = DisplayDiagnosticType(program, field_type);
    if (param.m_CopyBound && !field_type.Copyable()) {
        return "type " + shown + " does not implement Copy";
    }
    if (param.m_PlainBound && !PlainType(program, field_type)) {
        return "type " + shown + " does not implement Plain";
    }
    if (param.m_ShareBound && !MarkerType(program, field_type, true)) {
        return "type " + shown + " does not implement Share";
    }
    if (param.m_TransferBound && !MarkerType(program, field_type, false)) {
        return "type " + shown + " does not implement Transfer";
    }
    if (param.m_ReloadSafeBound && !MarkerType(program, field_type, MarkerKind::kReloadSafe)) {
        return "type " + shown + " does not implement ReloadSafe";
    }
    if (param.m_RecordBound && !is_meta_record(program, field_type)) {
        return "type " + shown + " does not implement meta::Record";
    }
    if (param.m_EnumBound && !is_meta_enum(program, field_type)) {
        return "type " + shown + " does not implement meta::Enum";
    }
    if (!param.m_Linear && HoldsLinearParameter(program, field_type)) {
        return "type " + shown + " is linear, which '" + param.m_Name + "' does not admit";
    }
    if (param.m_OwnedBound) {
        const GenericParam* declared = field_type.m_Form == Type::Form::Parameter
                                           ? ScopeTypeParameter(program, field_type)
                                           : nullptr;
        if (!SatisfiesOwned(field_type, declared)) {
            return "type " + shown + " does not implement Owned";
        }
    }
    if (!param.m_Ref && !param.m_FnSignature && StoresBorrow(field_type)) {
        return "type " + shown + " holds a borrow, which '" + param.m_Name +
               "' does not admit (write `<ref " + param.m_Name + ": ...>`)";
    }
    for (size_t j = 0; j < param.m_Interfaces.size(); ++j) {
        const auto* interface = param.m_Interfaces[j].second;
        const auto& written =
            j < param.m_InterfaceArgs.size() ? param.m_InterfaceArgs[j] : std::vector<Type>{};
        if (!SatisfiesBound(program, field_type, interface, written)) {
            return "type " + shown + " does not implement " +
                   BoundDisplay(program, interface, written);
        }
        if (OutputIsSelf(program, interface)) {
            GenericParam one = param;
            one.m_Interfaces = {param.m_Interfaces[j]};
            one.m_InterfaceArgs.clear();
            if (j < param.m_InterfaceArgs.size()) {
                one.m_InterfaceArgs.push_back(param.m_InterfaceArgs[j]);
            }
            const auto output =
                project_associated(program, one, field_type, projection_type(param.m_Type, "Output"));
            if (output.m_Form != Type::Form::Parameter && output != field_type) {
                std::string why = "type " + shown;
                why.append(" has ").append(BoundDisplay(program, interface, written));
                why.append(".Output = ").append(DisplayDiagnosticType(program, output));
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
    return DisplayDiagnosticType(program, type);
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
        for (const auto& [alias, index] : unit.m_Imports) {
            add_unique(&program.m_Units[index]->m_Module);
            for (const auto& [sym_name, sym] : program.m_Units[index]->m_ImportedSymbols) {
                if (sym.m_Reexported) {
                    add_unique(&program.m_Units[sym.m_Unit]->m_Module);
                }
            }
        }
        for (const auto& [sym_name, sym] : unit.m_ImportedSymbols) {
            add_unique(&program.m_Units[sym.m_Unit]->m_Module);
        }
        cached_reexport_homes_ready_ = true;
    }
    return cached_reexport_homes_;
}
// D1106: a `pub(pkg)` method whose module belongs to another package than this unit's.
bool Checker::foreign_package_only(const Function& f, const Module& home) const {
    if (!f.m_PackageOnly) {
        return false;
    }
    const auto* owner = FindDeclaringUnit(program, home);
    return owner && !SamePackage(*owner, unit);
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
        std::ranges::find(unit.m_ImplicitImportUses, home) == unit.m_ImplicitImportUses.end()) {
        unit.m_ImplicitImportUses.push_back(home);
    }
}
BodySymbols& Checker::Symbols() { return symbols_; }
void Checker::replay_concrete_generic_call(const Function* fn, std::vector<Type> args, Unit* use_unit,
                                  Span call_span) {
    if (!program.m_Navigating && fn && !fn->m_Builtin) {
        concrete_generic_calls.push_back({fn, std::move(args), use_unit, call_span});
    }
}
const std::vector<std::pair<const Function*, std::string>>& Checker::default_self_hits() const {
    return default_self_equated_hits;
}
std::unordered_set<std::string> Checker::default_interface_self_params(const Unit& u,
                                                                     const Function& fn) {
    std::unordered_set<std::string> names;
    for (const auto& iface : u.m_Module.m_Interfaces) {
        for (const auto& req : iface.m_Requirements) {
            if (req.m_DefaultTemplate == &fn) {
                for (const auto& gp : iface.m_Generics) {
                    if (gp.m_DefaultType && gp.m_DefaultType->m_Name == "Self") {
                        names.insert(gp.m_Name);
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
    if (a.m_Form == Type::Form::Parameter && b.m_Form == Type::Form::Parameter) {
        if (a.m_Name == "Self" && self_eq_params.contains(b.m_Name.Str())) {
            if (matched_params) {
                matched_params->push_back(b.m_Name.Str());
            }
            return true;
        }
        if (b.m_Name == "Self" && self_eq_params.contains(a.m_Name.Str())) {
            if (matched_params) {
                matched_params->push_back(a.m_Name.Str());
            }
            return true;
        }
        return false;
    }
    if (a.m_Form != b.m_Form || a.m_Length != b.m_Length) {
        return false;
    }
    if ((a.m_Form == Type::Form::Named || a.m_Form == Type::Form::Parameter) && a.m_Name != b.m_Name) {
        return false;
    }
    if ((a.m_Element != nullptr) != (b.m_Element != nullptr) ||
        (a.m_Element &&
         !default_self_types_match(*a.m_Element, *b.m_Element, self_eq_params, matched_params))) {
        return false;
    }
    if ((a.m_Error != nullptr) != (b.m_Error != nullptr) ||
        (a.m_Error &&
         !default_self_types_match(*a.m_Error, *b.m_Error, self_eq_params, matched_params))) {
        return false;
    }
    if ((a.m_Args != nullptr) != (b.m_Args != nullptr)) {
        return false;
    }
    if (a.m_Args) {
        if (a.m_Args->size() != b.m_Args->size()) {
            return false;
        }
        for (size_t i = 0; i < a.m_Args->size(); ++i) {
            if (!default_self_types_match((*a.m_Args)[i].m_Type, (*b.m_Args)[i].m_Type, self_eq_params,
                                          matched_params)) {
                return false;
            }
        }
    }
    if ((a.m_Params != nullptr) != (b.m_Params != nullptr)) {
        return false;
    }
    if (a.m_Params) {
        if (a.m_Params->size() != b.m_Params->size()) {
            return false;
        }
        for (size_t i = 0; i < a.m_Params->size(); ++i) {
            if (!default_self_types_match((*a.m_Params)[i], (*b.m_Params)[i], self_eq_params,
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
    if (current_function && current_function->m_DefaultBodyTemplate &&
        t.m_Form == Type::Form::Parameter && t.m_Name == "Self") {
        const_cast<Function*>(current_function)->m_DefaultNeedsRecord = true;
        return true;
    }
    return false;
}
bool Checker::is_self_enum_ok(const Type& t) {
    if (current_function && current_function->m_DefaultBodyTemplate &&
        t.m_Form == Type::Form::Parameter && t.m_Name == "Self") {
        const_cast<Function*>(current_function)->m_DefaultNeedsEnum = true;
        return true;
    }
    return false;
}
// The `extern C let / var` binding id at the root of place `e`, or -1.
int Checker::foreign_root(const Expr& e) const {
    const Expr* root = &e;
    while ((root->m_Kind == Expr::Kind::Member || root->m_Kind == Expr::Kind::Index) &&
           !root->m_Args[0]->m_Type.Reference()) {
        root = root->m_Args[0].Get();
    }
    return root->m_Kind == Expr::Kind::Name && symbols_.IsForeign(root->m_Symbol) ? root->m_Symbol
                                                                              : -1;
}
// H7.4: E0802 for a `@codegen::target_feature` name the target's table lacks.
void Checker::target_feature_declaration(const Function& f) {
    for (const auto& a : f.m_Annotations) {
        if (a.m_Space != "codegen" || a.m_Name != "target_feature" || !a.m_Text) {
            continue;
        }
        std::vector<std::string> names{*a.m_Text};
        names.insert(names.end(), a.m_MoreTexts.begin(), a.m_MoreTexts.end());
        for (const auto& name : names) {
            if (!known_target_feature(*program.m_Target, name)) {
                fail_nonthrowing(s, "E0802",
                                 "@codegen::target_feature: unknown feature '" + name +
                                     "' for target " + std::string(program.m_Target->name) +
                                     " (names are LLVM's: `avx2`, `fma`, `neon`, ..)",
                                 a.m_Span);
                return;
            }
        }
    }
    // A method meeting an interface requirement is reachable through `&dyn I` and bound
    // generics, whose calls name the requirement (no features): no guard could see it.
    // Refused like Rust's safe trait methods; the method calls a feature fn in a guard.
    const bool meets =
        f.m_ConformanceStatement || f.m_ConformanceQualifier || !f.m_AlsoImplements.empty() ||
        std::ranges::any_of(program.m_ConformanceMethods,
                            [&](const auto& entry) { return entry.second.first == &f; });
    if (meets) {
        fail_nonthrowing(
            s, "E0851",
            "@codegen::target_feature on '" + f.m_Name +
                "', which meets an interface requirement: `&dyn` and bound-generic "
                "calls cannot be guarded; note: keep the method plain and call a "
                "@codegen::target_feature fn from it inside an `arch::has_feature` guard",
            f.m_Span);
        return;
    }
    // A Simd over 16 bytes travels in YMM / ZMM registers only with the callee's features,
    // so a caller without them passes it differently (crash). Refused until the Agni ABI
    // passes it by hidden pointer (D-H7.3, hardening-debt H7.3 abi row).
    const auto wide = [](const Type& t) { return t.Simd() && SimdLayout(t).m_Size > 16; };
    bool refused = wide(f.m_Result);
    for (const auto& p : f.m_Parameters) {
        refused = refused || wide(p.m_Type);
    }
    if (refused) {
        fail_nonthrowing(s, "E0901",
                         "a @codegen::target_feature fn cannot take or return a Simd over 16 bytes "
                         "by value yet; note: pass a slice or a "
                         "reference, or split into 16-byte vectors",
                         f.m_Span);
        return;
    }
}
// H7.4: E0851 unless every feature `f` needs is enabled here: an `unsafe { }` block, the
// enclosing fn's own features (with what they imply), a has_feature guard, or the profile.
std::vector<std::string> Checker::enabled_target_features() const {
    std::vector<std::string> have;
    if (current_function) {
        have = target_feature_closure(*program.m_Target, current_function->m_TargetFeatures);
        const auto inherited = target_feature_closure(
            *program.m_Target, current_function->m_InheritedTargetFeatures);
        have.insert(have.end(), inherited.begin(), inherited.end());
    }
    for (const auto& guard : feature_guards) {
        const auto closure = target_feature_closure(*program.m_Target, guard);
        have.insert(have.end(), closure.begin(), closure.end());
    }
    return have;
}
// H7.4 slice 2: a closure literal checked here inherits what this context enables. Sound
// only because its body is checked right here at the literal (not when called), inside the
// same guards, so the set it records is the one the body was checked under.
void Checker::inherit_target_features(Function& closure) const {
    if (closure.m_Closure) {
        closure.m_InheritedTargetFeatures = enabled_target_features();
    }
}
void Checker::target_feature_use(const Function& f, Span span, std::string_view use) {
    target_feature_need(f.m_TargetFeatures, f.m_Name, span, use);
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
            !program.m_Build.target_feature(name)) {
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
    if (e.m_Kind == Expr::Kind::Binary && e.m_Text == "&&" && e.m_Args.size() == 2) {
        feature_guard_names(*e.m_Args[0], names);
        feature_guard_names(*e.m_Args[1], names);
    } else if (e.m_Kind == Expr::Kind::PointerMethod && e.m_Text == "arch.has_feature") {
        names.push_back(e.m_Args[0]->m_Text);
    }
}
// H7.4 slice 2: the names a false condition proves: `!chain` gives the chain's names, and
// `a || b` false makes both false (their names joined). Anything else proves nothing.
void Checker::feature_exit_names(const Expr& e, std::vector<std::string>& names) {
    if (e.m_Kind == Expr::Kind::Binary && e.m_Text == "||" && e.m_Args.size() == 2) {
        feature_exit_names(*e.m_Args[0], names);
        feature_exit_names(*e.m_Args[1], names);
    } else if (e.m_Kind == Expr::Kind::Unary && e.m_Text == "!" && e.m_Args.size() == 1) {
        feature_guard_names(*e.m_Args[0], names);
    }
}
std::optional<Checker::VendorRow> Checker::vendor_row(const Expr& e) {
    if (!program.m_CheckIndex || e.m_Kind != Expr::Kind::Call || e.m_TypeArgs || scopes.HasLocalRoot(e.m_Text) ||
        functions.contains(e.m_Text)) {
        return {};
    }
    const auto selected = FindModuleMember(program, unit, e.m_Text);
    if (!selected || selected->second.find('.') != std::string::npos) {
        return {};
    }
    for (size_t i = 0; i < arch_modules.size(); ++i) {
        if (program.m_CheckIndex->Declarations().ArchOwner(i) != selected->first) {
            continue;
        }
        // An actual function in an edited module is an ordinary declaration.
        for (const auto& f : selected->first->m_Functions) {
            if (f.m_Name == selected->second) {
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
        const auto decl = std::find_if(owner.m_Structures.begin(), owner.m_Structures.end(),
                                       [&](const auto& d) { return d.m_Name == spelled; });
        const auto repr =
            spec == arch_vectors.end() ? std::nullopt : SimdAlias(std::string(spec->repr));
        if (!repr || decl == owner.m_Structures.end() || !decl->m_PublicSymbol ||
            !decl->m_Distinct || decl->m_Poisoned || decl->m_Fields.size() != 1 ||
            decl->m_Fields.front().m_Type !=
                Type::SimdOf(CanonicalType(repr->first), repr->second)) {
            fail_nonthrowing(s, "E0801",
                             "missing or invalid shipped vendor vector '" + std::string(spelled) +
                                 "'",
                             span);
            return Type{};
        }
        t = decl->m_Type;
    } else if (const auto alias = SimdAlias(std::string(spelled))) {
        t = Type::SimdOf(CanonicalType(alias->first), alias->second); // D-C394
    }
    return pointer ? Type::Compose(is_const ? Type::Form::ConstPointer : Type::Form::Pointer, t) : t;
}
// H7.5 slice 4 (D-C395): an immediate operand (`_mm_shuffle_ps(a, b, 0x1B)`, NEON
// `vgetq_lane_s32(v, 3)`) is a constant expression of a value clang accepts, else E0852;
// lowering bakes it into a per-value thunk.
void Checker::vendor_immediate(const ArchIntrinsic& row, const std::string& name, size_t index,
                      const Expr& arg) {
    const bool known =
        arg.m_Constant && *arg.m_Constant >= -(Wide(1) << 40) && *arg.m_Constant <= (Wide(1) << 40);
    if (known && arch_immediate_body(row, static_cast<long long>(*arg.m_Constant))) {
        return;
    }
    fail_nonthrowing(s, "E0852",
                     name + " argument " + std::to_string(index + 1) + " is an immediate: " +
                         (arg.m_Constant ? std::string("this value is not accepted")
                                       : std::string("it must be a constant expression")) +
                         " (accepted: " + arch_immediate_values(row) + ")",
                     arg.m_Span);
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
    if (std::string_view{program.m_Target->arch} != arch) {
        fail_nonthrowing(s, "E0802",
                         "std::arch::" + name + " needs " +
                             (arch == "x86_64" ? "an x86-64" : "an AArch64") +
                             " target (this is " + std::string(program.m_Target->name) +
                             "); note: guard the module use with "
                             "a target condition",
                         e->m_Span);
        return true;
    }

    const auto params = split_arch_list(row->params);
    if (e->m_Args.size() != params.size()) {
        fail_nonthrowing(s, "E0127",
                         name + " takes " + std::to_string(params.size()) + " argument(s) (" +
                             std::string(row->params) + ")",
                         e->m_Span);
        return true;
    }
    bool pointer_taking = false;
    for (size_t i = 0; i < e->m_Args.size() && i < params.size(); ++i) {
        const Type want = vendor_type(selected->owner, params[i], e->m_Span);
        if (aborted()) {
            return true;
        }
        pointer_taking = pointer_taking || want.Pointer();
        expression(e->m_Args[i], want);
        if (aborted()) {
            return true;
        }
        if (static_cast<int>(i) == row->imm) {
            vendor_immediate(*row, name, i, *e->m_Args[i]);
            if (aborted()) {
                return true;
            }
        }
    }
    if (pointer_taking && unsafe_depth == 0) {
        record_rule_failure(
            *this, s, diagnostic_rules::missing_unsafe, e->m_Span,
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
    target_feature_need(features, name, e->m_Span, "call to");
    if (aborted()) {
        return true;
    }
    const Type result_type = vendor_type(selected->owner, row->result, e->m_Span);
    if (aborted()) {
        return true;
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Text = "arch.vendor." + std::string(row->name);
    e->m_Type = result_type;
    e->m_IsPlace = false;
    return true;
}
// H7.8 (D-H7.11): `fast::sin(x)` through `std::math::fast`, a compiler builtin
// over `f32` / `Simd<f32, N>` (lowering/math_fast.cpp: inline polynomial IR, plain IEEE
// mul / add, no FMA, so a lane equals the scalar result bit for bit).
const FastMathRole* Checker::fast_math_role(const Expr& e) {
    const auto* fast_owner = program.m_CheckIndex
                                 ? program.m_CheckIndex->Declarations().FastMathOwner()
                                 : nullptr;
    if (!fast_owner || e.m_Kind != Expr::Kind::Call || e.m_TypeArgs || scopes.HasLocalRoot(e.m_Text) ||
        functions.contains(e.m_Text)) {
        return nullptr;
    }
    const auto selected = FindModuleMember(program, unit, e.m_Text);
    if (!selected || selected->first != fast_owner) {
        return nullptr;
    }
    // A declaration in an editor overlay takes precedence over the table.
    for (const auto& f : selected->first->m_Functions) {
        if (f.m_Name == selected->second) {
            return nullptr;
        }
    }
    const auto row = std::ranges::find(k_FastMathRoles, selected->second, &FastMathRole::m_Name);
    return row == k_FastMathRoles.end() ? nullptr : &*row;
}
bool Checker::fast_math_operand(const Type& t) {
    return t == Type{"f32"} || (t.Simd() && *t.m_Element == Type{"f32"});
}
// The operand type a fast call works in: the first argument's Simd<f32, N> hint, else f32
// (an unsuffixed literal is f32 here).
Type Checker::fast_math_type(const E& e) {
    if (!e->m_Args.empty()) {
        const auto h = hint(e->m_Args[0]);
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
    if (e->m_Args.size() != arity) {
        fail_nonthrowing(s, "E0127",
                         "fast::" + op + " takes " + (arity == 1 ? "one" : "two") +
                             " f32 / Simd<f32, N> argument" + (arity == 1 ? "" : "s of one type"),
                         e->m_Span);
        return true;
    }
    for (auto& arg : e->m_Args) {
        expression(arg, t);
        if (aborted()) {
            return true;
        }
        dereference(arg);
        if (aborted()) {
            return true;
        }
        if (!fast_math_operand(arg->m_Type) || !(arg->m_Type == t)) {
            fail_nonthrowing(s, "E0102",
                             "fast::" + op + " expects " + display_type(t) +
                                 " (f32 or Simd<f32, N>), found " + display_type(arg->m_Type),
                             arg->m_Span);
            return true;
        }
    }
    const Type result_type = op == "sin_cos" ? MakeTuple(program, &unit, {t, t}, e->m_Span) : t;
    if (aborted()) {
        return true;
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Type = result_type;
    e->m_CastType = t;
    e->m_IsPlace = false;
    e->m_Text = "fast." + op;
    return true;
}
// H7.4 (spec 15 SIMD rule 8): `arch::has_feature("name")`, a literal name the target's table
// knows (E0802); lowering folds profile features and reads the detected word otherwise.
void Checker::has_feature_call(E& e) {
    const bool wrong_count = e->m_TypeArgs || e->m_Args.size() != 1;
    if (wrong_count || e->m_Args[0]->m_Kind != Expr::Kind::Integer ||
        e->m_Args[0]->m_Literal != Expr::Literal::Text) {
        fail_nonthrowing(s, wrong_count ? "E0127" : "E0102",
                         "arch::has_feature takes one feature name text literal "
                         "(`arch::has_feature(\"avx2\")`)",
                         e->m_Span);
        return;
    }
    const auto& name = e->m_Args[0]->m_Text;
    if (!known_target_feature(*program.m_Target, name)) {
        fail_nonthrowing(s, "E0802",
                         "arch::has_feature: unknown feature '" + name + "' for target " +
                             std::string(program.m_Target->name) +
                             " (names are LLVM's: `avx2`, `fma`, `neon`, ..)",
                         e->m_Args[0]->m_Span);
        return;
    }
    // A name the profile lacks and the runtime cannot detect would fold to false: refuse.
    if (!program.m_Build.target_feature(name) && runtime_feature_bit(*program.m_Target, name) < 0) {
        fail_nonthrowing(
            s, "E0802",
            "arch::has_feature: feature '" + name + "' cannot be detected at run time on " +
                std::string(program.m_Target->name) +
                "; note: enable it in the profile's `cpu` / `features` instead",
            e->m_Args[0]->m_Span);
        return;
    }
    const Type sv = StringViewType(program, s, e->m_Span);
    if (aborted()) {
        return;
    }
    expression(e->m_Args[0], sv);
    if (aborted()) {
        return;
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Text = "arch.has_feature";
    e->m_Type = Type{"bool"};
    e->m_IsPlace = false;
}
// D667: `let r = *p` copies the pointee out with no loan, like `p.read()` (D665): a value
// read of a raw-rooted place whose type holds a borrow is E0102; `&*p` (D662) and writes
// stay places. Generic instances re-check through `raw_value_read`.
void Checker::raw_value_check(Expr& e) {
    if (place_operands.contains(&e)) {
        return;
    }
    const Expr* root = &e;
    while ((root->m_Kind == Expr::Kind::Member || root->m_Kind == Expr::Kind::Index) &&
           !root->m_Args[0]->m_Type.Reference()) {
        root = root->m_Args[0].Get();
    }
    if (root->m_Kind != Expr::Kind::Dereference || !root->m_Args[0]->m_Type.Pointer()) {
        return;
    }
    e.m_RawValueRead = true;
    if (StoresBorrow(e.m_Type)) {
        fail_nonthrowing(s, "E0102",
                         "`*p` copies `" + display_type(e.m_Type) +
                             "` out of raw memory with no lifetime; a pointee holding a borrow "
                             "cannot be read by value; reborrow a field with `&(*p).f` instead",
                         e.m_Span);
        return;
    }
}
// D110: `move local.f..` of a field that needs cleanup -> record its path for lowering's
// per-field drop flags. Whether the move is allowed is the borrow checker's call. In a
// generic fn a field of a parameter type may need cleanup in some instance: record it too
// (instances copy the paths; a flag whose field needs no cleanup there is never read).
void Checker::record_partial_move(const Expr& moved) {
    if (!current_function || moved.m_Kind != Expr::Kind::Member ||
        !(moved.m_Type.NeedsCleanup() || TypeMentionsParameter(moved.m_Type))) {
        return;
    }
    std::vector<size_t> path;
    const Expr* at = &moved;
    for (; at->m_Kind == Expr::Kind::Member; at = at->m_Args[0].Get()) {
        path.push_back(at->m_FieldIndices[0]);
    }
    if (at->m_Kind != Expr::Kind::Name && at->m_Kind != Expr::Kind::Temporary) {
        return;
    }
    if (at->m_Symbol < 0 || !at->m_LinkName.Empty()) {
        return;
    }
    std::reverse(path.begin(), path.end());
    auto& moves = current_function->m_PartialMoves;
    std::pair<int, std::vector<size_t>> entry{at->m_Symbol, std::move(path)};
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
        written.m_Args = std::move(args);
        auto type = ResolveType(program, unit, written, span);
        if (aborted()) {
            return nullptr;
        }
        auto aliased = program.m_Enumerations->find(type.m_Name);
        return aliased == program.m_Enumerations->end() ? nullptr : aliased->second;
    }
    auto found = program.m_Enumerations->find(target->m_Name + '.' + member);
    if (found == program.m_Enumerations->end()) {
        return nullptr;
    }
    if (target != &module && !found->second->m_PublicSymbol) {
        record_stop(s, diagnostic_rules::with_subject(
                           s, "E0111", "enum '" + name + "' is private to module " + target->m_Name,
                           span,
                           PrivateDeclaration{target->m_Name, found->second->m_Name,
                                              found->second->m_Span}));
        return nullptr;
    }
    RequireVisibleMember(program, unit, *target, member, name, span);
    if (aborted()) {
        return nullptr;
    }
    if (found->second->m_Poisoned) {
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
        if (expected && expected->m_Traits && expected->m_Traits->m_Enumeration) {
            enumeration = program.m_Enumerations->at(expected->m_Name);
        }
        if (!enumeration) {
            fail_nonthrowing(s, "E0102",
                             "a contextual enum variant requires an expected enum type", span);
            return std::nullopt;
        }
    } else {
        enumeration = enum_named(name.substr(0, dot), span,
                                 path && path->m_TypeArgsOnType ? path->m_TypeArgs : nullptr);
        if (aborted()) {
            return std::nullopt;
        }
    }
    if (!enumeration) {
        return {};
    }
    if (!enumeration->m_Generics.empty()) {
        // R4c c5 (D472): `Opt<u8>.some` names the instance; a bare `Opt.some` takes the
        // expected instance of the template (a let annotation, parameter, match scrutinee).
        if (path && path->m_TypeArgs && path->m_TypeArgsOnType) {
            Type written{name.substr(0, dot)};
            written.m_Args = path->m_TypeArgs;
            auto instance = ResolveType(program, unit, written, span);
            if (aborted()) {
                return std::nullopt;
            }
            enumeration = program.m_Enumerations->at(instance.m_Name);
        } else if (auto e = expected ? program.m_Enumerations->find(expected->m_Name)
                                     : program.m_Enumerations->end();
                   e != program.m_Enumerations->end() && e->second->m_InstanceOf == enumeration) {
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
    for (size_t i = 0; i < enumeration->m_Variants.size(); ++i) {
        const auto& variant = enumeration->m_Variants[i];
        if (variant.m_Name == tag && variant.m_Inactive) {
            // H5.4b (D-H5.11): unresolved in this configuration; say what activates it.
            std::string message = "enum variant '";
            message.append(tag).append("' is inactive in this configuration (needs");
            for (const auto& condition : variant.m_TargetConditions) {
                message.append(" ").append(TargetAnnotationText(condition));
            }
            message.append(")");
            fail_nonthrowing(s, "E0100", message, span);
            return std::nullopt;
        }
        if (variant.m_Name == tag) {
            return std::pair{enumeration, i};
        }
    }
    ProbeVariant(program, unit, *enumeration, tag);
    fail_nonthrowing(s, "E0100", "unknown enum variant '" + tag + "'", span);
    return std::nullopt;
}
std::pair<const Field*, size_t> Checker::variant_field(const Enumeration& enumeration, size_t variant,
                                              const std::string& name, Span span) {
    const auto& fields = enumeration.m_Variants[variant].m_Fields;
    for (size_t i = 0; i < fields.size(); ++i) {
        if (fields[i].m_Name == name) {
            if (!fields[i].m_PublicSymbol && enumeration.m_ModuleName != module.m_Name) {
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
    if (!type.Integer() && !type.Character()) {
        fail_nonthrowing(s, "E0102",
                         "literal and range patterns need an integer or char, found " +
                             display_type(type),
                         values.front().m_Span);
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
        const Wide low = bound(pattern.m_Low);
        if (aborted()) {
            return {};
        }
        const Wide high = pattern.m_High ? bound(pattern.m_High) : low;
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
