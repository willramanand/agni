#include "sema/types/resolve.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "analysis/resolution_index.h"
#include "base/depth_limits.h"
#include "diagnostic_rules.hpp"
#include "diagnostics/diagnostic.h"
#include "diagnostics/recovery.h"
#include "language/lang_items.h"
#include "model/borrow_traits.h"
#include "model/declarations.h"
#include "model/display.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/module.h"
#include "model/program.h"
#include "model/type.h"
#include "model/type_name.h"
#include "model/unit.h"
#include "model/wide_constant.h"
#include "sema/associated_types.h"
#include "sema/body/completion.h"
#include "sema/body/worker_context.h"
#include "sema/generics/bounds.h"
#include "sema/generics/instance_borrows.h"
#include "sema/generics/interface_bounds.h"
#include "sema/generics/self_types.h"
#include "sema/lookup_diagnostics.h"
#include "sema/member_lookup.h"
#include "sema/passes/c_signatures.h"
#include "sema/passes/deprecation.h"
#include "sema/passes/deprecation_scope.h"
#include "sema/types/aliases.h"
#include "sema/types/array_storage.h"
#include "sema/types/c_representation.h"
#include "sema/types/construction.h"
#include "sema/types/language_types.h"
#include "sema/types/length_folding.h"
#include "sema/types/resolve_alias.h"
#include "sema/types/result_positions.h"
#include "sema/types/simd.h"
#include "sema/types/template_resolution.h"
#include "sema/types/type_limits.h"
#include "sema/types/void_result.h"
#include "sema/visibility.h"
#include "source/package_spelling.h"
#include "source/source_file.h"
#include "source/span.h"
#include "syntax/annotations.h"
#include "target.hpp"

namespace crux {

// Diagnostics show both spellings of an aliased type (top level only): `Bytes
// (= u8[4])`.
std::string DisplayWithAlias(const Program& program, const Type& type) {
  auto shown = display_diagnostic_type(program, type);
  return type.spelling.empty() ? shown : type.spelling + " (= " + shown + ")";
}
namespace {
Type ResolveTypeShape(Program& program, Unit& unit, const Type& type, Span span,
                      const LocalNames* locals) {
  if (type.fn_pointer()) {
    // R4d d2 (spec 11 Function pointers): a thin `ptr` to code with this
    // signature.
    std::vector<Type> params;
    for (const auto& param : *type.params) {
      auto resolved = ResolveType(program, unit, param, span, locals);
      if (HasThreadBail()) {
        return Type{};
      }
      if (resolved.name == "void") {
        VoidResultUse::Fail(program, ActiveUnitSource(unit), span,
                            ValueRequirement::FunctionParameter);
        return Type{};
      }
      params.push_back(std::move(resolved));
    }
    auto result = ResolveType(program, unit, *type.element, span, locals);
    if (HasThreadBail()) {
      return Type{};
    }
    if (type.c_fn_pointer()) {
      // R6a.7: the parts of a C pointer cross the C boundary (R6a.1 / R6a.6
      // rule). `spelled` is the written part: native `bool` is refused,
      // `c_bool` (which resolves to bool) is the C one, as in an `export C fn`
      // signature.
      const auto c_part = [&](const Type& t, const Type& spelled,
                              bool is_result) {
        const bool native_bool = SpellsNativeBool(program, unit, spelled);
        const bool scalar = t.form == Type::Named && !t.character() &&
                            t.bits() != 0 && t.bits() <= 64 && !native_bool;
        if (scalar || t.pointer() || t.c_fn_pointer() || t.null_niche() ||
            CRecord(program, t) || IsCDistinctValue(program, t) ||
            (t.form == Type::Named && t.integer() && t.bits() == 128) ||
            (is_result && t.form == Type::Named && t.name == "void")) {
          return;
        }
        if (t.is_tuple_type()) {
          RecordThreadStop(
              ActiveUnitSource(unit), "E0609",
              "tuple type '" + display_diagnostic_type(program, t) +
                  "' cannot be exposed in a C function pointer type; "
                  "use a `c struct`",
              span);
          return;
        }
        RecordThreadStop(
            ActiveUnitSource(unit), "E0609",
            "native type '" + display_name(t.name.str()) +
                "' cannot be exposed in a C function pointer type; use "
                "C scalars, raw pointers or c struct",
            span);
      };
      for (size_t i = 0; i < params.size(); ++i) {
        c_part(params[i], (*type.params)[i], false);
        if (HasThreadBail()) {
          return Type{};
        }
      }
      c_part(result, *type.element, true);
      if (HasThreadBail()) {
        return Type{};
      }
      if (CheckCallingConventionNonThrowing(program, ActiveUnitSource(unit),
                                            type.fn_abi(), span) !=
              ThreadBailKind::kNone ||
          HasThreadBail()) {
        return Type{};
      }
    }
    auto made = Type::function_pointer(std::move(params), std::move(result),
                                       type.c_fn_pointer(), type.c_variadic(),
                                       type.fn_abi());
    const auto mentions = [](const auto& self, const Type& t) -> bool {
      if (t.form == Type::Parameter || (t.traits && t.traits->parametric)) {
        return true;
      }
      if (t.params) {
        for (const auto& p : *t.params) {
          if (self(self, p)) {
            return true;
          }
        }
      }
      return (t.element && self(self, *t.element)) ||
             (t.error && self(self, *t.error));
    };
    // RF2.d.2 (F-035): a signature over generic params (`fn(&mut Boxed<T>)`) is
    // substituted per instance (substitute / unify / the instantiator map
    // params via map_signature); an `extern C fn(T)` stays E0901: its C type
    // check needs concrete parts.
    if (made.c_fn_pointer() && mentions(mentions, made)) {
      RecordThreadStop(ActiveUnitSource(unit), "E0901",
                       "C function pointer types over generic "
                       "parameters are not implemented",
                       span);
      return Type{};
    }
    if (made.element->contains_borrow()) {
      RecordThreadStop(
          ActiveUnitSource(unit), "E0901",
          "a function pointer returning a borrow is not implemented", span);
      return Type{};
    }
    return made;
  }
  if (type.form == Type::Named && type.args &&
      SimdTemplate(program, unit, type.name.str())) {
    // H7.3 (spec SIMD rule 1): compiler-known, no import (like Slice / Result;
    // D907).
    const auto& written = *type.args;
    if (written.size() != 2 || written[0].value || !written[1].value) {
      RecordThreadStop(
          ActiveUnitSource(unit), "E0102",
          "Simd takes a lane type and a lane count: Simd<T, N>", span);
      return Type{};
    }
    auto lane =
        ResolveType(program, unit, written[0].type, written[0].span, locals);
    if (HasThreadBail()) {
      return Type{};
    }
    Wide lanes = 0;
    {
      const PlaceholderScope placeholder_scope;
      lanes = FoldLengthValue(program, unit, *written[1].value, locals);
    }
    if (HasThreadBail()) {
      return Type{};
    }
    return SimdType(ActiveUnitSource(unit), lane, lanes, written[1].span);
  }
  if (type.form == Type::Named && !type.args) {
    if (const auto alias = SimdAlias(type.name.str());
        alias && !ShadowsSimd(program, unit, type.name.str())) {
      return Type::simd_of(canonical_type(alias->first), alias->second);
    }
  }
  if (type.args) {
    return ResolveTemplateType(program, unit, type, span, locals);
  }
  if (type.form == Type::Tuple) {
    std::vector<Type> resolved;
    resolved.reserve(type.params ? type.params->size() : 0);
    if (type.params) {
      for (const auto& elem : *type.params) {
        auto part = ResolveType(program, unit, elem, span, locals);
        if (HasThreadBail()) {
          return Type{};
        }
        if (part.name == "void") {
          VoidResultUse::Fail(program, ActiveUnitSource(unit), span,
                              ValueRequirement::TupleElement);
          return Type{};
        }
        resolved.push_back(std::move(part));
      }
    }
    return MakeTuple(program, &unit, std::move(resolved), span);
  }
  if (type.form == Type::Result) {
    auto value = ResolveType(program, unit, *type.element, span, locals);
    if (HasThreadBail()) {
      return Type{};
    }
    auto error = ResolveType(program, unit, *type.error, span, locals);
    if (HasThreadBail()) {
      return Type{};
    }
    if (error.name == "void") {
      VoidResultUse::Fail(program, ActiveUnitSource(unit), span,
                          ValueRequirement::ResultError);
      return Type{};
    }
    auto result = Type::result(std::move(value), std::move(error));
    return ResolveResultShape(program, unit, result, span);
  }
  if (type.form == Type::Array) {
    auto element = ResolveType(program, unit, *type.element, span, locals);
    if (HasThreadBail()) {
      return Type{};
    }
    if (element.name == "void") {
      VoidResultUse::Fail(program, ActiveUnitSource(unit), span,
                          ValueRequirement::ArrayElement);
      return Type{};
    }
    // PF1.b (D1036): arrays and slices of borrowed elements (`StringView[N]`,
    // `Slice<StringView>`) are values whose loans are the join of their
    // elements' loans; the borrow checker treats the array level as transparent
    // (history.md#r4-rhift-spec-notes
    // `## PF1.b`).
    if (type.length == Type::unsized) {
      return Type::array(std::move(element), Type::unsized);
    }
    // Parsed lengths carry an expression; internally composed array types are
    // resolved.
    return type.length_expr
               ? ResolveArrayType(program, unit, std::move(element),
                                  *type.length_expr, locals)
               : Type::array(std::move(element), type.length);
  }
  if (type.form == Type::Optional) {
    auto element = ResolveType(program, unit, *type.element, span, locals);
    if (HasThreadBail()) {
      return Type{};
    }
    if (element.name == "void") {
      VoidResultUse::Fail(program, ActiveUnitSource(unit), span,
                          ValueRequirement::OptionalPayload);
      return Type{};
    }
    return Type::compose(Type::Optional, std::move(element));
  }
  if (type.fn_interface()) {
    RecordThreadStop(
        ActiveUnitSource(unit), "E0901",
        "a closure type " + DisplayWithAlias(program, type) +
            " is only usable behind `&` / `&mut` / `own`; for static "
            "dispatch write a bound `<F: Fn(..)>`",
        span);
    return Type{};
  }
  if ((type.reference() || type.form == Type::Owner) &&
      type.element->fn_interface()) {
    // R4d d3 slice 3 (D748): `&Fn(A): R` / `&mut FnMut(A): R`, a fat {env,
    // vtable} reference; the signature resolves (and is refused) like a `fn(A):
    // R` pointer's. d4 slice 3 (D753): `own Fn(..)` / `own FnMut(..)` / `own
    // FnOnce(..)` own the env.
    const std::string& spelled = type.element->name.str();
    const std::string kind = spelled.substr(0, spelled.find('('));
    if (kind == "FnOnce" && type.form == Type::SharedReference) {
      RecordThreadStop(
          ActiveUnitSource(unit), "E0901",
          "`&FnOnce(..)` is not implemented (FnOnce consumes its closure: "
          "take `&mut FnOnce(..)` or `own FnOnce(..)`)",
          span);
      return Type{};
    }
    const bool transfer = type.element->fn_interface_transfer();
    std::string tail = spelled.substr(kind.size());
    if (transfer) {
      constexpr std::string_view kSuffix = "+Transfer";
      if (tail.ends_with(kSuffix)) {
        tail.resize(tail.size() - kSuffix.size());
      }
    }
    Type pointer = *type.element;
    pointer.form = Type::FnPointer;
    pointer.name = "fn" + tail;
    auto resolved = ResolveType(program, unit, pointer, span, locals);
    if (HasThreadBail()) {
      return Type{};
    }
    if (!resolved.fn_pointer()) {
      return resolved;
    }
    return Type::compose(type.form,
                         Type::fn_interface_type(kind, *resolved.params,
                                                 *resolved.element, transfer));
  }
  if (type.reference()) {
    // R4d d1 (spec 11 Object safety): `&I` / `&mut I` naming an interface is a
    // fat interface reference; a generic interface (`&I<A>`) is not
    // dispatchable yet.
    if (const auto* interface =
            ReferenceInterface(program, unit, *type.element, span)) {
      Type referent(TypeName(interface->module_name + '.' + interface->name));
      referent.form = Type::Interface;
      return Type::compose(type.form, std::move(referent));
    }
    if (HasThreadBail()) {
      return Type{};
    }
    auto element = ResolveType(program, unit, *type.element, span, locals);
    if (HasThreadBail()) {
      return Type{};
    }
    if (element.name == "void") {
      VoidResultUse::Fail(program, ActiveUnitSource(unit), span,
                          ValueRequirement::ReferencePayload);
      return Type{};
    }
    // R4b b7 (D745) + DF.3b slice 3 (D765, spec 6): a reference to any
    // borrow-carrying value (`& &T`, `&Slice<T>`, `&mut &T`, a ref struct)
    // carries two-level loans; a borrow stored through `&mut` must carry the
    // loans the referent already holds there (DF.2, D128; K8 E0204 in
    // src/borrow).
    return Type::compose(type.form, std::move(element));
  }
  if (type.pointer()) {
    // `void*` / `const void*` are opaque pointers; any pointee is allowed
    // (H2.1a), a `c opaque` one too (only here: R6a.7 slice 3).
    ActiveOpaquePointee(program) = true;
    auto element = ResolveType(program, unit, *type.element, span, locals);
    if (HasThreadBail()) {
      return Type{};
    }
    return Type::compose(type.form, std::move(element));
  }
  if (type.form == Type::Owner) {
    if (const auto* interface =
            ReferenceInterface(program, unit, *type.element, span)) {
      Type referent(TypeName(interface->module_name + '.' + interface->name));
      referent.form = Type::Interface;
      return Type::compose(Type::Owner, std::move(referent));
    }
    if (HasThreadBail()) {
      return Type{};
    }
    auto element = ResolveType(program, unit, *type.element, span, locals);
    if (HasThreadBail()) {
      return Type{};
    }
    if (element.contains_ref_struct()) {
      RecordThreadStop(
          ActiveUnitSource(unit),
          diagnostic_rules::error(
              ActiveUnitSource(unit), diagnostic_rules::storage_owned_ref_struct,
              span,
              "a ref struct cannot be placed in owned storage" +
                  BorrowedInstanceNote(program, element),
              "declare-owner",
              "Store an owned value and borrow it locally when needed."));
      return Type{};
    } else if (stores_borrow(element)) {
      RecordThreadStop(
          ActiveUnitSource(unit),
          diagnostic_rules::error(
              ActiveUnitSource(unit), diagnostic_rules::storage_owned_borrow,
              span, "owned storage cannot contain borrowed references",
              "declare-owner",
              "Store an owned value and borrow it locally when needed."));
      return Type{};
    }
    if (element.name == "void") {
      VoidResultUse::Fail(program, ActiveUnitSource(unit), span,
                          ValueRequirement::OwnerPayload);
      return Type{};
    }
    return Type::compose(Type::Owner, std::move(element));
  }
  if (type.bits() || type.name == "void") {
    return canonical_type(type.name);
  }
  if (type.form == Type::Named && program.target) {
    // R6a.1 (spec 14): a target C scalar is its fixed-width type on this target
    // (the spelling stays for display); `c_bool` is bool inside Agni, distinct
    // only in C signatures (E0609 refuses a written native `bool` there).
    if (const char* fixed = c_scalar_type(*program.target, type.name.str())) {
      auto made = canonical_type(fixed);
      made.spelling = type.name.str();
      return made;
    }
  }
  if (type.form == Type::Named && type.name == "never") {
    RecordThreadStop(ActiveUnitSource(unit), "E0102",
                     "`never` is valid only as a function result type", span);
    return Type{};
  }
  if (const auto builtin = unit.builtin_types.find(type.name.str());
      builtin != unit.builtin_types.end()) {
    // D780 / SA.5: an imported lang item is its struct (traits included).
    return LangItemType(program, builtin->second, ActiveUnitSource(unit), span);
  }
  if (type.name.find('.') != std::string::npos) {
    // Written public paths and resolved leaf paths select the same role.
    for (const auto& [path, id] :
         {std::pair{Type::string_view_path, LangItem::StringView},
          std::pair{Type::cstr_path, LangItem::CStr},
          std::pair{Type::wstr_path, LangItem::WStr}}) {
      if (type.name == path || type.name == lang_item_spec(id).path) {
        return LangItemType(program, id, ActiveUnitSource(unit), span);
      }
    }
  }
  if (const auto* active_params = ActiveTypeParameters(program);
      active_params && type.name.find('.') == std::string::npos) {
    for (const auto& parameter : *active_params) {
      if (parameter.name == type.name && !parameter.const_type) {
        return parameter.type;
      }
    }
  }
  if (const auto* active_params = ActiveTypeParameters(program);
      active_params && type.form == Type::Named) {
    // R4c c5 slice 2 (D475): `T.Name` = associated type Name of a bound of T,
    // an opaque projection leaf until an instance substitutes T
    // (project_associated).
    const std::string spelled = type.name.str();
    const auto dot = spelled.find('.');
    for (const auto& parameter : *active_params) {
      if (dot == std::string::npos ||
          parameter.name != spelled.substr(0, dot) || parameter.const_type) {
        continue;
      }
      const auto name = spelled.substr(dot + 1);
      bool declared = false;
      bool borrows = false;
      bool copies = false;  // RF2.d.7 (F-049): `type Name: Copy;`
      bool plain_proj = false;
      bool share_proj = false;
      bool transfer_proj = false;
      bool reload_safe_proj = false;
      for (const auto& [owner, interface] : parameter.interfaces) {
        for (const auto& a : interface->types) {
          if (a.name != name) {
            continue;
          }
          declared = true;
          borrows = borrows || a.ref;
          copies = copies || associated_copies(a);
          if (owner) {
            if (const auto* b = AssociatedTypeBound(program, *owner, a)) {
              plain_proj = plain_proj || b->plain_bound;
              share_proj = share_proj || b->share_bound;
              transfer_proj = transfer_proj || b->transfer_bound;
              reload_safe_proj = reload_safe_proj || b->reload_safe_bound;
            }
          }
        }
        if (!declared && name.ends_with(".Op")) {
          const auto method = std::string_view(name).substr(0, name.size() - 3);
          for (const auto& r : interface->requirements) {
            if (r.name == method && r.async_function) {
              declared = true;
              borrows = borrows ||
                        AsyncRequirementBorrows(program, owner, *interface, r);
              break;
            }
          }
        }
      }
      for (const auto& q : parameter.projections) {
        if (q.name == spelled) {
          plain_proj = plain_proj || q.plain_bound;
          share_proj = share_proj || q.share_bound;
          transfer_proj = transfer_proj || q.transfer_bound;
          reload_safe_proj = reload_safe_proj || q.reload_safe_bound;
        }
      }
      if (declared && parameter.type.form != Type::Parameter) {
        // RF2.d.2 (F-030): an instance's field `B.Device` with B bound to its
        // argument (instantiate binds the template's params to the args): the
        // argument's type.
        return project_associated(
            program, parameter, parameter.type,
            projection_type(Type{parameter.name}, name, borrows, copies,
                            plain_proj, share_proj, transfer_proj,
                            reload_safe_proj));
      }
      if (!declared) {
        std::string message = "type parameter '" + parameter.name;
        message += "' has no associated type '";
        message += name;
        message += "': no interface in its bounds declares `type ";
        message += name;
        message += ";`";
        RecordThreadStop(ActiveUnitSource(unit), "E0100", message, span);
        return Type{};
      }
      if (name == "Output" &&
          std::ranges::any_of(parameter.interfaces, [&](const auto& i) {
            return OutputIsSelf(program, i.second);
          })) {
        return parameter.type;  // D740: `T.Output` of an operator bound is T
      }
      return projection_type(parameter.type, name, borrows, copies, plain_proj,
                             share_proj, transfer_proj, reload_safe_proj);
    }
  }
  Module* target = &unit.module;
  std::string member = type.name;
  if (auto selected = FindModuleMember(program, unit, member)) {
    target = selected->first;
    member = selected->second;
  } else if (member.find('.') != std::string::npos) {
    RecordThreadStop(
        ActiveUnitSource(unit), "E0110",
        "unknown module qualification '" + member +
            "'; '::' selects modules and '.' selects type members",
        span);
    return Type{};
  }
  if (TypeAlias* found_alias = FindAlias(*target, member)) {
    TypeAlias& alias = *found_alias;
    // Poison gates checking only: an editor lookup still reaches a resolved
    // target (D224).
    if (alias.poisoned && !(program.navigating && alias.resolved)) {
      RecordThreadPoisoned();
      return Type{};
    }
    if (!alias.generics.empty()) {
      // A generic alias expands per use (instantiate_type); its parametric
      // template target is no type of its own.
      if (program.navigating) {
        RecordThreadPoisoned();
        return Type{};
      }
      RecordThreadStop(
          ActiveUnitSource(unit), "E0102",
          "generic type alias '" + type.name.str() + "' needs type arguments",
          span);
      return Type{};
    }
    if (target != &unit.module && !alias.public_symbol) {
      auto& src = ActiveUnitSource(unit);
      RecordThreadStop(
          src,
          diagnostic_rules::with_subject(
              src, "E0111",
              "type alias '" + type.name + "' is private to module " +
                  target->name,
              span, PrivateDeclaration{target->name, alias.name, alias.span}));
      return Type{};
    }
    RequireVisibleMember(program, unit, *target, member, type.name.str(), span);
    if (HasThreadBail()) {
      return Type{};
    }
    if (!alias.resolved) {
      // Navigation reads checker state only: resolving here would report into
      // the alias's unit and poison or level it outside checking. Checking that
      // stopped before the alias resolved leaves the path blank.
      if (program.navigating) {
        RecordThreadPoisoned();
        return Type{};
      }
      ResolveAlias(program, OwnerUnit(program, *target), alias);
      if (HasThreadBail() || !alias.resolved) {
        return Type{};
      }
    }
    if (const auto& owner = OwnerUnit(program, *target); owner.source) {
      annotations::DeprecationInfo info;
      if (annotations::ParseLeadingDeprecation(
              owner.source->text, alias.span.start, alias.span.end, info)) {
        EmitDeprecationWarning(program, unit, ActiveUnitSource(unit), span,
                               alias.name, info, &alias);
      }
    }
    const DeprecatedSuppressGuard dep_guard(true);
    ActiveAliasLevel(program) =
        std::max(ActiveAliasLevel(program), alias.level);
    if (ActiveTypeNesting(program) + alias.depth > GetDepthLimits().type) {
      RecordThreadStop(ActiveUnitSource(unit), "E0002", TypeNestingMessage(),
                       span);
      return Type{};
    }
    if (ActiveAliasTargetsResolving(program) == 0) {
      SpendResultPositions(program, ActiveUnitSource(unit),
                           alias.result_positions);
    }
    if (ActiveAliasResultPositions(program) > program.alias_result_budget) {
      RecordThreadStop(
          ActiveUnitSource(unit), "E0002",
          "type alias uses expand to more nested result positions than one "
          "per source byte (at least 4 Mi); results are tracked per position",
          span);
      return Type{};
    }
    auto resolved = *alias.resolved;
    resolved.spelling = type.name;
    return resolved;
  }
  RequireVisibleMember(program, unit, *target, member, type.name.str(), span);
  if (HasThreadBail()) {
    return Type{};
  }
  auto found = program.structures->find(target->name + "." + member);
  auto enumeration = program.enumerations->find(target->name + "." + member);
  if (enumeration != program.enumerations->end()) {
    if (target != &unit.module && !enumeration->second->public_symbol) {
      auto& src = ActiveUnitSource(unit);
      RecordThreadStop(src,
                       diagnostic_rules::with_subject(
                           src, "E0111",
                           "type '" + type.name + "' is private to module " +
                               target->name,
                           span,
                           PrivateDeclaration{target->name,
                                              enumeration->second->name,
                                              enumeration->second->span}));
      return Type{};
    }
    if (enumeration->second->poisoned && !program.navigating) {
      RecordThreadPoisoned();
      return Type{};
    }
    if (!enumeration->second->generics.empty() && !program.navigating) {
      RecordThreadStop(
          ActiveUnitSource(unit), "E0102",
          "generic enum '" + type.name + "' needs type arguments", span);
      return Type{};
    }
    {
      const Enumeration& base = enumeration->second->instance_of
                                    ? *enumeration->second->instance_of
                                    : *enumeration->second;
      if (const auto info = FindDeprecation(base.annotations)) {
        EmitDeprecationWarning(program, unit, ActiveUnitSource(unit), span,
                               base.name, *info, &base);
      }
    }
    return enumeration->second->type;
  }
  if (found == program.structures->end()) {
    if (StringImportName(member)) {
      // Legacy text names the member even for a qualified type. Adding
      // an unqualified import cannot repair a qualified use.
      FailLookup(program, unit, member, span, MissingLookup::kType,
                 type.name.str());
      return Type{};
    }
    if (auto* probe = OpenProbe(program, unit, type.name.str())) {
      probe->kind = CompletionProbe::Type;
      if (type.name.find('.') != std::string::npos) {
        probe->module = target->name;
      }
    }
    for (const auto& interface : target->interfaces) {
      if (interface.name == member) {
        // Spec 11: `&I` / `&mut I` dispatch dynamically (R4d d1); an owned
        // interface object is not implemented.
        RecordThreadStop(
            ActiveUnitSource(unit), "E0901",
            "interface '" + type.name +
                "' used as an owned value type is not implemented; "
                "borrow it as `&" +
                type.name + "` or use a generic bound `T: " + type.name + "`",
            span);
        return Type{};
      }
    }
    FailLookup(program, unit, type.name.str(), span, MissingLookup::kType);
    return Type{};
  }
  if (target != &unit.module && !found->second->public_symbol) {
    auto& src = ActiveUnitSource(unit);
    RecordThreadStop(
        src, diagnostic_rules::with_subject(
                 src, "E0111",
                 "type '" + type.name + "' is private to module " +
                     target->name,
                 span,
                 PrivateDeclaration{target->name, found->second->name,
                                    found->second->span}));
    return Type{};
  }
  if (found->second->poisoned && !program.navigating) {
    RecordThreadPoisoned();
    return Type{};
  }
  if (!found->second->generics.empty() && !program.navigating) {
    RecordThreadStop(
        ActiveUnitSource(unit), "E0102",
        "generic struct '" + type.name + "' needs type arguments", span);
    return Type{};
  }
  {
    const Structure& base = found->second->instance_of
                                ? *found->second->instance_of
                                : *found->second;
    if (const auto info = FindDeprecation(base.annotations)) {
      EmitDeprecationWarning(program, unit, ActiveUnitSource(unit), span,
                             base.name, *info, &base);
    }
  }
  return found->second->type;
}

}  // namespace

// Once nominal traits are final, every resolved type (including optional/result
// wrappers) is checked against array element rules and the prototype value-size
// bound.
Type ResolveType(Program& program, Unit& unit, const Type& type, Span span,
                 const LocalNames* locals) {
  const bool pointee = std::exchange(ActiveOpaquePointee(program), false);
  if (ActiveTypeNesting(program) >= GetDepthLimits().type) {
    RecordThreadStop(ActiveUnitSource(unit), "E0002", TypeNestingMessage(),
                     span);
    return Type{};
  }
  struct Nesting {
    size_t& depth;
    explicit Nesting(size_t& value) : depth(++value) {}
    Nesting(const Nesting&) = delete;
    Nesting& operator=(const Nesting&) = delete;
    ~Nesting() { --depth; }
  } nesting{ActiveTypeNesting(program)};
  auto resolved = ResolveTypeShape(program, unit, type, span, locals);
  if (HasThreadBail()) {
    return Type{};
  }
  if (!pointee && resolved.form == Type::Named && !resolved.args) {
    // R6a.7 slice 3 (spec 14): a `c opaque` type has no size or value; only
    // `N*`.
    if (auto found = program.structures->find(resolved.name);
        found != program.structures->end() && found->second->c_opaque) {
      RecordThreadStop(ActiveUnitSource(unit), "E0607",
                       "c opaque type '" + found->second->name +
                           "' has no size or value; use it behind a pointer ('" +
                           found->second->name + "*')",
                       span);
      return Type{};
    }
  }
  if (TypeNamesSpent(program) > program.type_name_budget) {
    RecordThreadStop(
        ActiveUnitSource(unit), "E0002",
        "distinct type names exceed " +
            std::to_string(Program::type_name_bytes_per_source_byte) +
            " bytes per source byte (at least 64 MiB); type aliases expand "
            "into names that spell the whole type",
        span);
    return Type{};
  }
  // Navigation only names the type: storage rules are checking's (a poisoned
  // type has no layout to check them against).
  if (program.traits_final && !program.navigating) {
    if (ActiveInstanceNesting(program) > 0) {
      // A field of an instance being made: its layout (and `own L<T>?` reaches
      // the pointee's) is not measured yet, SettlePendingInstances checks it.
      ActiveDeferredStorage(program).push_back(
          {resolved, span, &unit, UninitLinearArrayScope::Enabled()});
      return resolved;
    }
    auto& src = ActiveUnitSource(unit);
    ValidateArrayStorage(program, src, resolved, span);
    if (HasThreadBail()) {
      return Type{};
    }
    // One charge per spelled use: the outermost frame, not inside an alias
    // target.
    if (ActiveTypeNesting(program) == 1 &&
        ActiveAliasTargetsResolving(program) == 0) {
      ChargeNominalResults(program, src, resolved, span);
      if (HasThreadBail()) {
        return Type{};
      }
    }
  }
  return resolved;
}

}  // namespace crux
