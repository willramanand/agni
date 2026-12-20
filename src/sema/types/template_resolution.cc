#include "sema/types/template_resolution.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "diagnostic_rules.hpp"
#include "diagnostics/diagnostic.h"
#include "diagnostics/recovery.h"
#include "language/lang_items.h"
#include "model/borrow_traits.h"
#include "model/declarations.h"
#include "model/display.h"
#include "model/generic_param.h"
#include "model/module.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "sema/body/worker_context.h"
#include "sema/generics/bound_diagnostics.h"
#include "sema/generics/const_arguments.h"
#include "sema/generics/instance_borrows.h"
#include "sema/generics/instance_bounds.h"
#include "sema/generics/parameters.h"
#include "sema/lookup_diagnostics.h"
#include "sema/member_lookup.h"
#include "sema/passes/deprecation.h"
#include "sema/types/aliases.h"
#include "sema/types/array_storage.h"
#include "sema/types/construction.h"
#include "sema/types/resolve.h"
#include "sema/types/resolve_alias.h"
#include "sema/types/void_result.h"
#include "sema/visibility.h"
#include "source/source_file.h"
#include "source/span.h"
#include "syntax/annotations.h"

namespace crux {

// R4c c5: the generic struct / enum template a type path names (no reports;
// nulls when the path names something else).
std::pair<Structure*, Enumeration*> FindTemplate(Program& program, Unit& unit,
                                                 const std::string& name,
                                                 Module** owner) {
  Module* target = &unit.module;
  std::string member = name;
  if (auto selected = FindModuleMember(program, unit, member)) {
    target = selected->first;
    member = selected->second;
  } else if (member.find('.') != std::string::npos) {
    return {};
  }
  *owner = target;
  const auto key = target->name + "." + member;
  if (auto s = program.structures->find(key);
      s != program.structures->end() && !s->second->generics.empty()) {
    return {s->second, nullptr};
  }
  if (auto e = program.enumerations->find(key);
      e != program.enumerations->end() && !e->second->generics.empty()) {
    return {nullptr, e->second};
  }
  return {};
}
Type ResolveTemplateType(Program& program, Unit& unit, const Type& type,
                         Span span, const LocalNames* locals) {
  const auto& written = *type.args;
  Module* target = nullptr;
  auto [structure, enumeration] =
      FindTemplate(program, unit, type.name.str(), &target);
  TypeAlias* alias =
      structure || enumeration
          ? nullptr
          : FindGenericAlias(program, unit, type.name.str(), &target);
  if (!structure && !enumeration && !alias) {
    // Resolve the bare name first so unknown names, private types and
    // unsupported interface values keep their ordinary diagnostics.
    auto& src = ActiveUnitSource(unit);
    const auto at = GenericNameSpan(src, type.name.str(), written, span);
    ResolveType(program, unit, Type{type.name}, at, locals);
    if (HasThreadBail()) {
      return Type{};
    }
    RecordThreadStop(
        src, "E0102",
        "type '" + type.name + "' is not generic; drop the type arguments", at);
    return Type{};
  }
  const bool is_public = structure     ? structure->public_symbol
                         : enumeration ? enumeration->public_symbol
                                       : alias->public_symbol;
  if (target != &unit.module && !is_public) {
    auto& src = ActiveUnitSource(unit);
    if (alias) {
      RecordThreadStop(
          src,
          diagnostic_rules::with_subject(
              src, "E0111",
              "type alias '" + type.name + "' is private to module " +
                  target->name,
              span, PrivateDeclaration{target->name, alias->name, alias->span}));
      return Type{};
    }
    RecordThreadStop(
        src, diagnostic_rules::with_subject(
                 src, "E0111",
                 "type '" + type.name + "' is private to module " +
                     target->name,
                 span,
                 PrivateDeclaration{
                     target->name,
                     structure ? structure->name : enumeration->name,
                     structure ? structure->span : enumeration->span}));
    return Type{};
  }
  if (const auto selected = FindModuleMember(program, unit, type.name.str())) {
    RequireVisibleMember(program, unit, *target, selected->second,
                         type.name.str(), span);
    if (HasThreadBail()) {
      return Type{};
    }
  }
  const bool poisoned = structure     ? structure->poisoned
                        : enumeration ? enumeration->poisoned
                                      : alias->poisoned;
  if (poisoned && !program.navigating) {
    RecordThreadPoisoned();
    return Type{};
  }
  if (alias) {
    if (const auto& owner = OwnerUnit(program, *target); owner.source) {
      annotations::DeprecationInfo info;
      if (annotations::ParseLeadingDeprecation(
              owner.source->text, alias->span.start, alias->span.end, info)) {
        auto& src = ActiveUnitSource(unit);
        EmitDeprecationWarning(
            program, unit, src,
            GenericNameSpan(src, type.name.str(), written, span), alias->name,
            info, alias);
      }
    }
  } else if (structure) {
    if (const auto info = FindDeprecation(structure->annotations)) {
      auto& src = ActiveUnitSource(unit);
      EmitDeprecationWarning(
          program, unit, src,
          GenericNameSpan(src, type.name.str(), written, span), structure->name,
          *info, structure);
    }
  } else if (enumeration) {
    if (const auto info = FindDeprecation(enumeration->annotations)) {
      auto& src = ActiveUnitSource(unit);
      EmitDeprecationWarning(
          program, unit, src,
          GenericNameSpan(src, type.name.str(), written, span),
          enumeration->name, *info, enumeration);
    }
  }
  if (alias && !alias->resolved) {
    // The template check (cycles, unknown names) runs once, before any
    // expansion; navigation never resolves (see resolve_type's alias path).
    if (program.navigating) {
      RecordThreadPoisoned();
      return Type{};
    }
    ResolveAlias(program, OwnerUnit(program, *target), *alias);
    if (HasThreadBail()) {
      return Type{};
    }
  }
  const auto& generics = structure     ? structure->generics
                         : enumeration ? enumeration->generics
                                       : alias->generics;
  if (written.size() != generics.size()) {
    auto& src = ActiveUnitSource(unit);
    RecordThreadStop(
        src, "E0102",
        "type '" + type.name + "' takes " + std::to_string(generics.size()) +
            " type argument(s), got " + std::to_string(written.size()),
        GenericNameSpan(src, type.name.str(), written, span));
    return Type{};
  }
  std::vector<Type> args;
  for (size_t i = 0; i < written.size(); ++i) {
    const auto& param = generics[i];
    if (param.const_type) {
      args.push_back(ConstTypeArgument(program, unit, param, type.name.str(),
                                       written[i], locals));
      if (HasThreadBail()) {
        return Type{};
      }
      continue;
    }
    if (written[i].value) {
      RecordThreadStop(ActiveUnitSource(unit), "E0102",
                       "type parameter '" + param.name + "' of '" + type.name +
                           "' takes a type, not a constant",
                       written[i].span);
      return Type{};
    }
    const bool uninit_arg = program.is_lang_item(LangItem::Uninit, structure);
    const UninitLinearArrayScope uninit_scope(uninit_arg);
    auto arg = written[i].resolved ? written[i].type
                                   : ResolveType(program, unit, written[i].type,
                                                 written[i].span, locals);
    if (HasThreadBail()) {
      return Type{};
    }
    if (arg.name == "void") {
      VoidResultUse::Fail(program, ActiveUnitSource(unit), written[i].span,
                          ValueRequirement::TypeArgument);
      return Type{};
    }
    if (!param.ref && !param.owned_bound && !param.fn_signature &&
        stores_borrow(arg)) {
      RejectBorrowedArgument(program, ActiveUnitSource(unit), written[i].span,
                             param, arg, type.name.str(),
                             BoundOwner(program, generics), false);
      if (HasThreadBail()) {
        return Type{};
      }
    } else if (!param.ref && param.fn_signature && param.transfer_bound &&
               stores_borrow(arg)) {
      RecordThreadStop(
          ActiveUnitSource(unit),
          diagnostic_rules::make_diagnostic(
              ActiveUnitSource(unit), diagnostic_rules::borrow_transfer_capture,
              written[i].span,
              "closure for '" + param.name + "' in '" + type.name.str() +
                  "' borrows its captures, but a Transfer closure may outlive "
                  "this frame (move them in with `fn [move x, ..]`)",
              "pass-closure",
              "Pass a closure whose captures own their data for the lifetime "
              "of the task.",
              param.name));
      return Type{};
    }
    // HX1.4 (L1418): a `<linear U>` parameter of the enclosing body counts too
    // (`let s: Shared<U>? = ..`, a `Box<U>` parameter), not only a linear
    // struct.
    if (!param.linear &&
        (arg.contains_linear() || HoldsLinearParameter(program, arg))) {
      // DF.4a (D824 for types): a plain `T` may drop or leak a linear argument.
      std::string message = "type ";
      message += display_diagnostic_type(program, arg);
      message += " is linear, but '";
      message += param.name;
      message += "' in '";
      message += type.name.str();
      message += "' does not admit linear types (declare `<linear ";
      message += param.name;
      message += ">`)";
      RecordThreadStop(ActiveUnitSource(unit), "E0126", message,
                       written[i].span);
      return Type{};
    }
    args.push_back(std::move(arg));
  }
  if (alias) {
    // RF2.d.6 (F-035): bounded alias params check their args like an
    // instance's; concrete args before every conformance is known wait in
    // Program::alias_bound_checks.
    const bool bounded =
        std::ranges::any_of(generics, [](const GenericParam& p) {
          return p.copy_bound || p.plain_bound || p.share_bound ||
                 p.transfer_bound || p.reload_safe_bound || p.record_bound ||
                 p.enum_bound || p.no_drop_bound || p.owned_bound ||
                 p.fn_signature.has_value() || !p.interfaces.empty();
        });
    const bool concrete = std::ranges::none_of(
        args, [](const Type& a) { return TypeMentionsParameter(a); });
    if (bounded && !program.navigating) {
      if (!concrete || program.instance_bounds_ready) {
        CheckInstanceBounds(program, generics, args, alias->name, unit, span);
        if (HasThreadBail()) {
          return Type{};
        }
      } else {
        if (active_body_ctx && active_body_ctx->speculative) {
          DeferNonInstanceTask();
        }
        program.alias_bound_checks.emplace_back(alias, args, &unit, span);
      }
    }
    return ExpandGenericAlias(program, OwnerUnit(program, *target), *alias,
                              std::move(args), type);
  }
  return InstantiateType(program, structure, enumeration, std::move(args),
                         &unit, span);
}

}  // namespace crux
