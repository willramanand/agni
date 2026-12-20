#include "sema/generics/bounds.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "diagnostics/Recovery.hpp"
#include "language/LangItems.hpp"
#include "model/Declarations.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/associated_types.h"
#include "sema/body/worker_context.h"
#include "sema/generics/parameters.h"
#include "sema/generics/self_types.h"
#include "sema/generics/structural_bounds.h"
#include "sema/imported_symbols.h"
#include "sema/member_lookup.h"
#include "sema/passes/deprecation.h"
#include "sema/passes/signatures.h"
#include "sema/types/resolve.h"
#include "source/PackageSpelling.hpp"
#include "source/SourceFile.hpp"

namespace Agni {

namespace {
// Resolve all linear parameters before reading bounds. A function signature
// in one bound can name a parameter declared later in the same list.
void SyncParameterTraits(GenericParam& p) {
  if (p.type.form != Type::Parameter) {
    return;
  }
  if (!p.copy_bound && !p.plain_bound && !p.share_bound && !p.transfer_bound &&
      !p.reload_safe_bound && !p.linear_bound && !p.ref &&
      !(p.fn_signature && !p.transfer_bound)) {
    return;
  }
  if (!p.type.traits) {
    p.type.traits = std::make_shared<TypeTraits>();
  }
  p.type.traits->copyable = !p.linear_bound && (p.copy_bound || p.plain_bound);
  p.type.traits->linear = p.linear_bound;
  p.type.traits->linear_root = p.linear_bound;
  p.type.traits->plain = p.plain_bound;
  p.type.traits->share = p.share_bound;
  p.type.traits->transfer = p.transfer_bound;
  p.type.traits->reload_safe = p.reload_safe_bound;
  p.type.traits->borrows = p.ref || (p.fn_signature && !p.transfer_bound);
  p.type.traits->mutable_borrows =
      p.type.traits->borrows && !p.type.traits->copyable;
  p.type.traits->zero_valid = false;
}
void PrepareParameterTraits(std::vector<GenericParam>& generics) {
  for (auto& p : generics) {
    if (!p.interfaces.empty() && p.bounds.empty()) {
      continue;
    }
    p.linear_bound = p.linear;
    p.type.traits.reset();
    if (p.linear && p.type.form == Type::Parameter) {
      p.type.traits = std::make_shared<TypeTraits>();
      p.type.traits->copyable = false;
      p.type.traits->linear = true;
      p.type.traits->linear_root = true;
      p.type.traits->share = false;
      p.type.traits->transfer = false;
      p.type.traits->reload_safe = false;
      p.type.traits->plain = false;
      p.type.traits->zero_valid = false;
    }
  }
}
// Plain implies copyable (D677), which a Linear bound forbids (either order).
void RejectPlainLinear(Source& source, const GenericParam& p) {
  if (p.plain_bound && p.linear_bound) {
    RecordThreadStop(
        source, "E0102",
        "type parameter '" + p.name +
            "' cannot be both Plain and Linear (Plain types are copyable)",
        p.span);
    return;
  }
}
// Spec 11 gives the shipped Order one prerequisite. Resolve it after all
// written bounds so explicit Eq works in either order. Both lang items live in
// std.ops.
void ImplyOrderEquality(const Program& program, Source& source,
                        GenericParam& p) {
  const auto* eq = program.lang_interface(LangItem::Eq);
  Unit* owner = nullptr;
  for (const auto& [unit, bound] : p.interfaces) {
    if (program.is_lang_item(LangItem::Order, bound)) {
      owner = unit;
      break;
    }
  }
  if (!owner || !eq) {
    return;
  }
  for (size_t i = 0; i < p.interfaces.size(); ++i) {
    if (p.interfaces[i].second == eq) {
      if (!p.interface_args[i].empty()) {
        RecordThreadStop(
            source, "E0101",
            "Order requires Eq with Self; a bound cannot also name Eq with "
            "another argument",
            p.span);
        return;
      }
      return;
    }
  }
  // bounded_requirement_fails reads the member's added bounds from the end.
  p.interfaces.emplace(p.interfaces.begin(), owner, eq);
  p.interface_args.emplace(p.interface_args.begin());
}

}  // namespace
const GenericParam* AssociatedTypeBound(Program& program, Unit& owner,
                                        const AssociatedType& a) {
  if (a.bound.empty()) {
    return nullptr;
  }
  if (!a.bound_resolved) {
    if (active_body_ctx && active_body_ctx->speculative) {
      DeferNonInstanceTask();
      return nullptr;
    }
    a.bound_resolved = true;
    const auto* scope = ActiveTypeParameters(program);
    SetActiveTypeParameters(program, nullptr);
    struct Restore {
      Program& program;
      const std::vector<GenericParam>* scope;
      ~Restore() { SetActiveTypeParameters(program, scope); }
    } restore{program, scope};
    ResolveBounds(program, owner, a.bound, BoundSite::kLocal);
    if (HasThreadBail()) {
      return nullptr;
    }
    // RF2.d.7 (F-049): Copy / Plain / Share / Transfer join the interface
    // bounds.
    const auto& b = a.bound.front();
    if (b.linear_bound || b.reload_safe_bound || b.record_bound ||
        b.enum_bound) {
      RecordThreadStop(
          *owner.source, "E0901",
          "a linear / ReloadSafe / Record bound on associated type '" + a.name +
              "' is not supported",
          a.span);
      return nullptr;
    }
  }
  return &a.bound.front();
}

void ResolveBounds(Program& program, Unit& unit,
                   std::vector<GenericParam>& generics, BoundSite site) {
  const bool local = site == BoundSite::kLocal;
  Source* source_ptr = local ? ActiveUnitSource(unit) : unit.source;
  if (!source_ptr) {
    return;
  }
  auto& source = *source_ptr;
  PrepareParameterTraits(generics);
  for (auto& p : generics) {
    if (!p.interfaces.empty() && p.bounds.empty()) {
      if (!local) {
        SyncParameterTraits(p);
      }
      continue;
    }
    p.interfaces.clear();
    p.interface_args.clear();
    p.fn_signature.reset();
    p.fn_bound_mutable = p.fn_bound_once = false;
    p.copy_bound = p.plain_bound = false;
    p.share_bound = p.transfer_bound = p.reload_safe_bound = false;
    p.record_bound = p.enum_bound = false;
    p.no_drop_bound = p.owned_bound = false;
    if (p.default_type) {
      RecordThreadStop(
          source, "E0102",
          "type parameter '" + p.name +
              "' cannot have a default (defaults are for interface parameters)",
          p.span);
      return;
    }
    for (size_t bound_index = 0; bound_index < p.bounds.size(); ++bound_index) {
      const auto& path = p.bounds[bound_index];
      const TypeArguments* written_args = bound_index < p.bound_args.size()
                                              ? p.bound_args[bound_index].get()
                                              : nullptr;
      // R4d d3 slice 2 (D747): `F: Fn(A): R` / `FnMut(A): R` on a generic fn's
      // own parameter or `ref struct` type parameter; static dispatch per
      // closure type.
      if (path == "Fn" || path == "FnMut" || path == "FnOnce") {
        if (!p.fn_bound) {
          std::string message =
              "bound '" + path + "' needs its signature: write `";
          message += p.name;
          message += ": ";
          message += path;
          message += "(A): R`";
          RecordThreadStop(source, "E0102", std::move(message), p.span);
          return;
        }
        const bool has_transfer =
            !local &&
            std::ranges::any_of(p.bounds, [&](const std::string& bound) {
              return bound == "Transfer" && !HasScopeItem(unit, bound);
            });
        if (site != BoundSite::kFunction &&
            (site != BoundSite::kRefStruct || (!p.ref && !has_transfer))) {
          RecordThreadStop(
              source, "E0901",
              "a closure bound on a type's parameter is not implemented; "
              "bound a generic fn's parameter",
              p.span);
          return;
        }
        // R8.1 (D861): the Share / Transfer markers may join the Fn bound
        // (`F: FnOnce(): R + Transfer`, thread::spawn); markers read the
        // closure's captures.
        const auto other_bound = [](const std::string& bound) {
          return bound != "Share" && bound != "Transfer";
        };
        const auto others =
            std::count_if(p.bounds.begin(), p.bounds.end(), other_bound);
        if (others != 1 || p.linear) {
          RecordThreadStop(source, "E0901",
                           "a closure bound '" + path +
                               "' combined with other bounds "
                               "is not implemented; give '" +
                               p.name + "' only the Fn bound",
                           p.span);
          return;
        }
        // Part by part: the signature may name type parameters (`Fn(T): U`),
        // which a `fn(..)` pointer type may not (E0901).
        std::vector<Type> params;
        for (const auto& t : *p.fn_bound->params) {
          auto resolved = ResolveType(program, unit, t, p.span);
          if (HasThreadBail()) {
            return;
          }
          params.push_back(std::move(resolved));
        }
        const Type fn_res =
            ResolveType(program, unit, *p.fn_bound->element, p.span);
        if (HasThreadBail()) {
          return;
        }
        ValidateFnBoundLending(source, p, path, fn_res);
        if (HasThreadBail()) {
          return;
        }
        p.fn_signature =
            Type::function_pointer(std::move(params), fn_res, false);
        p.fn_bound_mutable = path == "FnMut";
        p.fn_bound_once = path == "FnOnce";
        continue;
      }
      // D-C130: the old bound spelling is an error whose fix is the prefix.
      if (path == "Linear") {
        RecordThreadStop(
            source, "E0102",
            "'Linear' is not a bound: write the prefix `<linear " + p.name +
                ">` (linear admission is a parameter prefix)",
            p.span);
        return;
      }
      // H2.3b (D575): `Plain` = builtin marker bound, satisfied exactly when
      // the inferred property holds (PlainType); no impl can grant it.
      if (path == "Plain") {
        if (p.plain_bound) {
          RecordThreadStop(source, "E0101", "duplicate bound 'Plain'", p.span);
          return;
        }
        p.plain_bound = true;
        RejectPlainLinear(source, p);
        if (HasThreadBail()) {
          return;
        }
        // D677: every Plain type is copyable, so `T: Plain` values copy.
        if (!p.type.traits) {
          p.type.traits = std::make_shared<TypeTraits>();
        }
        continue;
      }
      // H4.1: `Share` / `Transfer` = builtin marker bounds, satisfied exactly
      // when the structural property holds (MarkerType) or the type opts in
      // unsafely. A user item of that name in scope (declared or imported) is
      // not the builtin.
      if ((path == "Share" || path == "Transfer" || path == "ReloadSafe") &&
          !HasScopeItem(unit, path)) {
        bool& flag = path == "Share"      ? p.share_bound
                     : path == "Transfer" ? p.transfer_bound
                                          : p.reload_safe_bound;
        if (flag) {
          RecordThreadStop(source, "E0101", "duplicate bound '" + path + "'",
                           p.span);
          return;
        }
        flag = true;
        continue;
      }
      // D458 / D121: `Copy` is the builtin marker bound (stdlib/std/ops.agni
      // names it).
      if (path == "Copy") {
        if (p.copy_bound) {
          if (local) {
            RecordThreadStop(source, "E0101", "duplicate bound 'Copy'", p.span);
            return;
          }
          RecordThreadStop(source, "E0101", "duplicate bound '" + path + "'",
                           p.span);
          return;
        }
        p.copy_bound = true;
        if (p.linear_bound) {
          RecordThreadStop(
              source, "E0102",
              "type parameter '" + p.name +
                  "' cannot be both linear and Copy (linear types are "
                  "never copyable)",
              p.span);
          return;
        }
        if (p.copy_bound && !p.type.traits) {
          // A fresh traits object: the parameter's memoized facts are its own.
          p.type.traits = std::make_shared<TypeTraits>();
        }
        continue;
      }
      if (TryStructuralBound(source, p, path, HasScopeItem(unit, path))) {
        if (HasThreadBail()) {
          return;
        }
        continue;
      }
      Module* home = &unit.module;
      std::string name = path;
      if (auto dot = path.rfind('.'); dot != std::string::npos) {
        std::tie(home, name) = ExactMember(program, unit, path.substr(0, dot),
                                           path.substr(dot + 1));
      } else if (Module* imported =
                     FindImportedInterface(program, unit, name)) {
        home = imported;
      }
      if (!home) {
        RecordThreadStop(source, "E0102",
                         "unknown interface '" + DisplayName(path) + "'",
                         p.span);
        return;
      }
      const Interface* interface = nullptr;
      for (const auto& candidate : home->interfaces) {
        if (candidate.name == name) {
          interface = &candidate;
        }
      }
      if (!interface) {
        RecordThreadStop(source, "E0102",
                         "unknown interface '" + DisplayName(path) +
                             "' in the bounds of '" + p.name + "'",
                         p.span);
        return;
      }
      if (interface->poisoned) {
        RecordThreadPoisoned();
        return;
      }
      if (home != &unit.module && !interface->public_symbol) {
        RecordThreadStop(source, "E0111",
                         "interface '" + DisplayName(path) +
                             "' is private to module " + home->name,
                         p.span);
        return;
      }
      if (!local) {
        if (const auto info = FindDeprecation(interface->annotations)) {
          EmitDeprecationWarning(program, unit, source, p.span, interface->name,
                                 *info, interface);
        }
      }
      if (program.is_lang_item(LangItem::Record, interface)) {
        if (p.record_bound) {
          RecordThreadStop(source, "E0101", "duplicate bound 'Record'", p.span);
          return;
        }
        p.record_bound = true;
        continue;
      }
      if (program.is_lang_item(LangItem::Enum, interface)) {
        if (p.enum_bound) {
          RecordThreadStop(source, "E0101", "duplicate bound 'Enum'", p.span);
          return;
        }
        p.enum_bound = true;
        continue;
      }
      // c7 slice 3: an omitted interface arg takes its default (`T: ops::Add` =
      // `ops::Add<T>`). c7 slice 5 (D737): written args (`T: ops::Mul<f32>`)
      // are concrete types; one naming a type parameter waits (E0901).
      std::vector<Type> arguments;
      const size_t given = written_args ? written_args->size() : 0;
      if (given > interface->generics.size()) {
        RecordThreadStop(source, "E0102",
                         "interface " + DisplayName(path) + " takes " +
                             std::to_string(interface->generics.size()) +
                             " type argument(s), " + std::to_string(given) +
                             " given",
                         p.span);
        return;
      }
      for (size_t i = 0; i < given; ++i) {
        const auto& argument = (*written_args)[i];
        if (argument.value) {
          RecordThreadStop(source, "E0102", "interface type arguments are types",
                           argument.span);
          return;
        }
        auto resolved =
            ResolveType(program, unit, argument.type, argument.span);
        if (HasThreadBail()) {
          return;
        }
        if (TypeMentionsParameter(resolved)) {
          RecordThreadStop(source, "E0901",
                           "a bound argument naming a type parameter is not "
                           "implemented; write a concrete type",
                           argument.span);
          return;
        }
        arguments.push_back(std::move(resolved));
      }
      for (size_t i = given; i < interface->generics.size(); ++i) {
        if (!interface->generics[i].default_type) {
          RecordThreadStop(source, "E0102",
                           "bound " + DisplayName(path) +
                               " needs its type argument(s): " + "write `" +
                               p.name + ": " + DisplayName(path) + "<..>`",
                           p.span);
          return;
        }
      }
      Unit* owner = nullptr;
      for (auto& u : program.units) {
        if (&u->module == home) {
          owner = u.get();
        }
      }
      for (const auto& [_, earlier] : p.interfaces) {
        if (earlier == interface) {
          RecordThreadStop(source, "E0101",
                           "duplicate bound '" + DisplayName(path) + "'",
                           p.span);
          return;
        }
      }
      p.interfaces.emplace_back(owner, interface);
      p.interface_args.push_back(std::move(arguments));
    }
    ImplyOrderEquality(program, source, p);
    if (HasThreadBail()) {
      return;
    }
    // R4-2 (D1013): each bounded associated type of a bound gives the
    // projection `T.Name` its bounds (one level), so `T.Device` meets `D:
    // Device` and its methods dispatch per instance like `T`'s.
    p.projections.clear();
    if (p.type.form == Type::Parameter) {
      for (const auto& [owner, interface] : p.interfaces) {
        for (const auto& a : interface->types) {
          const auto* bound =
              owner ? AssociatedTypeBound(program, *owner, a) : nullptr;
          if (HasThreadBail()) {
            return;
          }
          if (!bound) {
            continue;
          }
          GenericParam q;
          q.name = p.name + "." + a.name;
          q.span = p.span;
          q.type =
              projection_type(p.type, a.name, a.ref, associated_copies(a),
                              bound->plain_bound, bound->share_bound,
                              bound->transfer_bound, bound->reload_safe_bound);
          q.interfaces = bound->interfaces;
          q.interface_args = bound->interface_args;
          // RF2.d.7 (F-049): the markers too (MarkerRule / PlainRule / bound
          // checks read them off the scope's projection).
          q.copy_bound = bound->copy_bound;
          q.plain_bound = bound->plain_bound;
          q.share_bound = bound->share_bound;
          q.transfer_bound = bound->transfer_bound;
          q.reload_safe_bound = bound->reload_safe_bound;
          p.projections.push_back(std::move(q));
        }
        AppendAsyncOpProjections(program, p, p.type, owner, *interface, p.span,
                                 p.name + ".");
        if (HasThreadBail()) {
          return;
        }
      }
    }
    // R8.1 (D861): `F: FnOnce(): R + Transfer` may outlive the caller's frame
    // (another thread runs it), so a Transfer closure bound does not imply
    // `ref`: the closure must own its captures (E0204 at the call) and the body
    // may box or store it.
    SyncParameterTraits(p);
  }
}

}  // namespace Agni
