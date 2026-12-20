#include <algorithm>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "capability_graph.hpp"
#include "diagnostics/Recovery.hpp"
#include "language/LangItems.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/instance_request.h"
#include "sema/body/worker_context.h"
#include "sema/effects/capture.h"
#include "sema/generics/instance_borrows.h"
#include "sema/generics/instance_bounds.h"
#include "sema/generics/parameters.h"
#include "sema/generics/settle_instances.h"
#include "sema/generics/type_parameters.h"
#include "sema/instance_types.h"
#include "sema/passes/deprecation_scope.h"
#include "sema/substitution.h"
#include "sema/types/array_storage.h"
#include "sema/types/construction.h"
#include "sema/types/resolve.h"
#include "sema/types/void_result.h"
#include "source/Span.hpp"
#include "target.hpp"

namespace Agni {

namespace {
// While an instance's fields resolve, their storage checks wait (ResolveType).
class InstanceNesting {
  Program& program_;

 public:
  explicit InstanceNesting(Program& owner) : program_(owner) {
    ++ActiveInstanceNesting(program_);
  }
  InstanceNesting(const InstanceNesting&) = delete;
  InstanceNesting& operator=(const InstanceNesting&) = delete;
  ~InstanceNesting() { --ActiveInstanceNesting(program_); }
};

// D481: instance nesting depth bound (rustc's default recursion limit is 128,
// clang's template instantiation depth 1024); written code nests a handful,
// self-growth reaches it in < 1 s.
constexpr size_t kGenericInstanceDepthLimit = 256;
// How deep a type nests instances through their args: a concrete instance its
// stored depth, composites their element's, everything else 0.
size_t InstanceDepth(const Program& program, const Type& type) {
  size_t depth = 0;
  if (type.element) {
    depth = InstanceDepth(program, *type.element);
  }
  if (type.error) {
    depth = std::max(depth, InstanceDepth(program, *type.error));
  }
  if (type.params) {
    for (const auto& p : *type.params) {
      depth = std::max(depth, InstanceDepth(program, p));
    }
  }
  if (type.form == Type::Named) {
    if (auto s = program.structures->find(type.name);
        s != program.structures->end()) {
      depth = std::max(depth, s->second->instance_depth);
    } else if (auto e = program.enumerations->find(type.name);
               e != program.enumerations->end()) {
      depth = std::max(depth, e->second->instance_depth);
    }
  }
  return depth;
}

}  // namespace
// The instance of a template for resolved arguments: found by name, else made
// (fields re-resolved from the template's written types with the parameters
// bound). UA: a generic type's instance carries its template's user annotations
// (type, fields, variants), so `@json::Skip` on a `Pair<T>` field holds for
// `Pair<i32>`. The field / variant lists match the template's one to one (made
// from them in order).
void CopyInstanceAnnotations(Structure& instance, const Structure& generic) {
  instance.user_annotations = generic.user_annotations;
  for (size_t i = 0; i < instance.fields.size() && i < generic.fields.size();
       ++i) {
    instance.fields[i].user_annotations = generic.fields[i].user_annotations;
  }
}
void CopyInstanceAnnotations(Enumeration& instance,
                             const Enumeration& generic) {
  instance.annotations = generic.annotations;
  instance.user_annotations = generic.user_annotations;
  for (size_t v = 0;
       v < instance.variants.size() && v < generic.variants.size(); ++v) {
    auto& variant = instance.variants[v];
    const auto& from = generic.variants[v];
    variant.user_annotations = from.user_annotations;
    for (size_t i = 0; i < variant.fields.size() && i < from.fields.size();
         ++i) {
      variant.fields[i].user_annotations = from.fields[i].user_annotations;
    }
  }
}

// E0860 (spec 12 Atomics rule 2): why `value` has no lock-free `Atomic<T>` on
// the target, or empty. Checked where the instance is made, so `Atomic<f32>`
// cannot be formed (the unconditional Share / Transfer markers on Atomic<T> are
// sound because only scalars and raw pointers pass).
std::string AtomicLockFree(const Program& program, const Type& value) {
  if (value.form == Type::Parameter) {
    return {};  // a generic body: each instance is checked where it is made
  }
  const std::string name(value.name.str());
  const bool flag = value.form == Type::Named && name == "bool";
  const bool wide =
      value.form == Type::Named && (name == "u128" || name == "i128");
  const std::string target = program.target->name;
  if (wide) {
    if (std::string_view(program.target->arch) == "x86_64") {
      return std::string(name)
          .append(" atomics on ")
          .append(target)
          .append(
              " need cx16 (cpu = \"x86-64-v2\"); use a Mutex or two 64-bit "
              "atomics");
    }
  } else if (!value.pointer() && !value.null_niche() && !flag &&
             !value.integer()) {
    // H4.2c (D889): `T*?` is one pointer word (null niche), so `Atomic<T*?>` is
    // lock-free.
    return std::string("no lock-free atomic for `")
        .append(display_diagnostic_type(program, value))
        .append("` on ")
        .append(target)
        .append(
            ": Atomic<T> holds bool, u8-u64, i8-i64, usize, isize or a raw "
            "pointer");
  }
  return {};
}
Type InstantiateType(Program& program, const Structure* structure,
                     const Enumeration* enumeration, std::vector<Type> args,
                     Unit* use, Span use_span) {
  if (!structure && !enumeration) {
    return Type{};
  }
  const EffectCaptureScope fx_scope(program);
  if (auto effect = fx_scope.Recorder()) {
    effect->TypeInstance(structure, enumeration, args);
  }
  const auto& generics =
      structure ? structure->generics : enumeration->generics;
  bool bounded = false;
  for (const auto& p : generics) {
    bounded = bounded || p.copy_bound || p.plain_bound || p.share_bound ||
              p.transfer_bound || p.reload_safe_bound || p.record_bound ||
              p.enum_bound || p.no_drop_bound || p.owned_bound ||
              p.fn_signature.has_value() || !p.interfaces.empty();
  }
  bool defer_bounds = false;
  if (use && !program.navigating) {
    bool concrete = true;
    for (const auto& a : args) {
      concrete = concrete && !TypeMentionsParameter(a);
    }
    if (bounded && (!concrete || program.instance_bounds_ready)) {
      CheckInstanceBounds(program, generics, args,
                          (structure ? structure->name : enumeration->name),
                          *use, use_span);
      if (HasThreadBail()) {
        return Type{};
      }
    }
    defer_bounds = bounded && concrete && !program.instance_bounds_ready;
  }
  // H4.2: `Atomic<T>` with a T that has no lock-free atomic is E0860 where it
  // is formed.
  if (use && !program.navigating &&
      program.is_lang_item(LangItem::Atomic, structure) && args.size() == 1) {
    if (const auto why = AtomicLockFree(program, args[0]); !why.empty()) {
      if (Source* err_src = ActiveUnitSource(*use)) {
        RecordThreadStop(*err_src, "E0860", why, use_span);
      }
      return Type{};
    }
  }
  std::string name =
      (structure ? structure->type.name : enumeration->type.name).str() + "<";
  bool parametric = false;
  for (size_t i = 0; i < args.size(); ++i) {
    parametric = parametric || TypeMentionsParameter(args[i]);
    if (i) {
      name += ", ";
    }
    name += args[i].name.str();
    if (parametric && args[i].form != Type::Named) {
      append_parameter_key(
          name, args[i],
          structure ? structure->module_name : enumeration->module_name);
    }
  }
  name += '>';
  if (defer_bounds) {
    if (active_body_ctx && active_body_ctx->speculative) {
      DeferNonInstanceTask();
      return Type{};
    }
    program.instance_bound_checks.emplace_back(name, use, use_span);
  }
  // A root recheck reusing a parametric instance another unit made reads that
  // unit's parameter leaves where a full check may have made it anew from the
  // root's: check in full instead.
  const Unit* root_for_use =
      program.units.empty() ? nullptr : program.units[0].get();
  const Unit* cur_checking_unit = ActiveCheckingUnit(program);
  const bool non_root_context =
      cur_checking_unit != nullptr && cur_checking_unit != root_for_use;
  const auto same_param_traits = [](auto&& self, const Type& a,
                                    const Type& b) -> bool {
    if (a.form != b.form) {
      return false;
    }
    const bool check_traits = a.form == Type::Parameter ||
                              (a.traits && a.traits->parametric) ||
                              (b.traits && b.traits->parametric);
    if (check_traits) {
      const bool ta = a.traits != nullptr;
      const bool tb = b.traits != nullptr;
      if (ta != tb) {
        return false;
      }
      if (ta && (a.traits->copyable != b.traits->copyable ||
                 a.traits->borrows != b.traits->borrows ||
                 a.traits->linear != b.traits->linear ||
                 a.traits->linear_root != b.traits->linear_root ||
                 a.traits->share != b.traits->share ||
                 a.traits->transfer != b.traits->transfer ||
                 a.traits->reload_safe != b.traits->reload_safe ||
                 a.traits->plain != b.traits->plain)) {
        return false;
      }
    }
    if (static_cast<bool>(a.element) != static_cast<bool>(b.element)) {
      return false;
    }
    if (a.element && !self(self, *a.element, *b.element)) {
      return false;
    }
    if (static_cast<bool>(a.error) != static_cast<bool>(b.error)) {
      return false;
    }
    if (a.error && !self(self, *a.error, *b.error)) {
      return false;
    }
    if (static_cast<bool>(a.params) != static_cast<bool>(b.params)) {
      return false;
    }
    if (a.params) {
      if (a.params->size() != b.params->size()) {
        return false;
      }
      for (size_t j = 0; j < a.params->size(); ++j) {
        if (!self(self, (*a.params)[j], (*b.params)[j])) {
          return false;
        }
      }
    }
    return true;
  };
  const auto reused_struct = [&](Structure& instance) {
    if (auto* ctx = active_body_ctx) {
      if (non_root_context) {
        ctx->touched_non_root_structs.push_back(&instance);
      }
      if (program.root_rechecking && !instance.root_made &&
          instance.type.traits && instance.type.traits->parametric) {
        ctx->reclaim_failed = true;
      }
      if (program.has_snapshot_hydrated && !program.root_rechecking &&
          !instance.root_made && instance.type.traits &&
          instance.type.traits->parametric && cur_checking_unit &&
          !cur_checking_unit->snapshot_hydrated &&
          instance.instance_args.size() == args.size()) {
        for (size_t i = 0; i < args.size(); ++i) {
          if (!same_param_traits(same_param_traits, instance.instance_args[i],
                                 args[i])) {
            ctx->snapshot_reclaim_failed = true;
            break;
          }
        }
      }
      return;
    }
    if (non_root_context) {
      instance.non_root_used = true;
    }
    if (program.root_rechecking && !instance.root_made &&
        instance.type.traits && instance.type.traits->parametric) {
      program.reclaim_failed = true;
    }
    if (program.has_snapshot_hydrated && !program.root_rechecking &&
        !instance.root_made && instance.type.traits &&
        instance.type.traits->parametric && cur_checking_unit &&
        !cur_checking_unit->snapshot_hydrated &&
        instance.instance_args.size() == args.size()) {
      for (size_t i = 0; i < args.size(); ++i) {
        if (!same_param_traits(same_param_traits, instance.instance_args[i],
                               args[i])) {
          program.snapshot_reclaim_failed = true;
          break;
        }
      }
    }
  };
  const auto reused_enum = [&](Enumeration& instance) {
    if (auto* ctx = active_body_ctx) {
      if (non_root_context) {
        ctx->touched_non_root_enums.push_back(&instance);
      }
      if (program.root_rechecking && !instance.root_made &&
          instance.type.traits && instance.type.traits->parametric) {
        ctx->reclaim_failed = true;
      }
      if (program.has_snapshot_hydrated && !program.root_rechecking &&
          !instance.root_made && instance.type.traits &&
          instance.type.traits->parametric && cur_checking_unit &&
          !cur_checking_unit->snapshot_hydrated &&
          instance.instance_args.size() == args.size()) {
        for (size_t i = 0; i < args.size(); ++i) {
          if (!same_param_traits(same_param_traits, instance.instance_args[i],
                                 args[i])) {
            ctx->snapshot_reclaim_failed = true;
            break;
          }
        }
      }
      return;
    }
    if (non_root_context) {
      instance.non_root_used = true;
    }
    if (program.root_rechecking && !instance.root_made &&
        instance.type.traits && instance.type.traits->parametric) {
      program.reclaim_failed = true;
    }
    if (program.has_snapshot_hydrated && !program.root_rechecking &&
        !instance.root_made && instance.type.traits &&
        instance.type.traits->parametric && cur_checking_unit &&
        !cur_checking_unit->snapshot_hydrated &&
        instance.instance_args.size() == args.size()) {
      for (size_t i = 0; i < args.size(); ++i) {
        if (!same_param_traits(same_param_traits, instance.instance_args[i],
                               args[i])) {
          program.snapshot_reclaim_failed = true;
          break;
        }
      }
    }
  };
  if (auto s = program.structures->find(name); s != program.structures->end()) {
    if (s->second->poisoned && !program.navigating) {
      RecordThreadPoisoned();
      return Type{};
    }
    reused_struct(*s->second);
    return s->second->type;
  }
  if (auto e = program.enumerations->find(name);
      e != program.enumerations->end()) {
    if (e->second->poisoned && !program.navigating) {
      RecordThreadPoisoned();
      return Type{};
    }
    reused_enum(*e->second);
    return e->second->type;
  }
  // Navigation reads checker state only (like an unresolved alias): making an
  // instance here would pay layout work and add program state outside checking.
  // Every instance a source spells was made by checking, so a lookup that
  // misses has nothing to describe.
  if (program.navigating) {
    RecordThreadPoisoned();
    return Type{};
  }
  if (active_body_ctx && active_body_ctx->speculative) {
    if (!parametric &&
        (!structure || (!structure->closure && !structure->async_fn))) {
      DeferredInstanceRequest req;
      req.kind = structure
                     ? DeferredInstanceRequest::Kind::kStructureInstance
                     : DeferredInstanceRequest::Kind::kEnumerationInstance;
      req.canonical_key = std::move(name);
      req.template_name =
          (structure ? structure->type.name : enumeration->type.name).str();
      req.args = std::move(args);
      req.use_span = use_span;
      DeferInstanceTask(std::move(req));
      return Type{};
    }
    DeferNonInstanceTask();
    return Type{};
  }
  // Polymorphic recursion (`struct S<T> { next: own S<Pair<T, T>>?; }`) makes
  // each instance from a bigger one, and the names of the interned composites
  // do not count it: the instance names spend the same per-source-byte budget,
  // so the growth ends in E0002 (a linear growth ends at the type nesting
  // limit).
  program.instance_name_bytes += name.size();
  if (program.instance_name_bytes > program.type_name_budget) {
    auto& unit = use ? *use
                     : *(structure ? structure->generic_unit
                                   : enumeration->generic_unit);
    RecordThreadStop(
        *unit.source, "E0002",
        "generic instance names exceed " +
            std::to_string(Program::type_name_bytes_per_source_byte) +
            " bytes per source byte (at least 64 MiB); a generic type that "
            "instantiates itself with ever larger arguments never ends",
        use ? use_span : (structure ? structure->span : enumeration->span));
    return Type{};
  }
  // D481: instance args nest through other instances
  // (`Holder<Tag<Holder<..>>>`), which the type nesting limit does not see (an
  // instance is one Named node) and rounds that make instances afresh
  // (destructor rooting) never deepen a request chain: count the nesting per
  // instance so self-growing instantiation stops here, long before the name
  // budget.
  size_t depth = 0;
  for (const auto& a : args) {
    depth = std::max(depth, InstanceDepth(program, a));
  }
  ++depth;
  if (depth > kGenericInstanceDepthLimit) {
    auto& unit = use ? *use
                     : *(structure ? structure->generic_unit
                                   : enumeration->generic_unit);
    RecordThreadStop(
        *unit.source, "E0002",
        "generic instance of '" +
            (structure ? structure->name : enumeration->name) +
            "' nests more than " + std::to_string(kGenericInstanceDepthLimit) +
            " levels of generic type arguments; a generic type or fn that "
            "instantiates "
            "itself with ever larger arguments never ends",
        use ? use_span : (structure ? structure->span : enumeration->span));
    return Type{};
  }
  // A root recheck keeps only instances made for other units
  // (forget_root_checking): the unit a phase visits decides (a root use through
  // a lib alias resolves in lib's unit).
  const Unit* root = program.units.empty() ? nullptr : program.units[0].get();
  // D1101: a request with no use site (a generic body's own spelling,
  // `Uninit<Self<T>>`) is the visited unit's; only with neither known is it the
  // root's.
  const bool root_made =
      use == root || !program.checking_unit || program.checking_unit == root;
  std::vector<GenericParam> bound = generics;
  for (size_t i = 0; i < bound.size(); ++i) {
    bound[i].type = args[i];
  }
  // Fields resolve with the parameters bound. After traits_final (an instance
  // made in a body) the initial field fold is provisional until the outermost
  // instance has all its fields: instances reach each other (`next: own
  // L<T>?`), so a layout needs the whole group resolved, and a failure poisons
  // the group (D201) instead of leaving a half-made instance for the next use
  // to find.
  const auto build = [&](bool& poisoned, auto&& resolve_fields, auto&& settle) {
    struct Guard {
      Program& program;
      bool& poisoned;
      bool active = true;
      ~Guard() {
        if (!active) {
          return;
        }
        poisoned = true;
        if (ActiveInstanceNesting(program) == 0) {
          DiscardPendingInstances(program);
        }
      }
    } guard{program, poisoned};
    {
      InstanceNesting nesting(program);
      const TypeParameters scope(program, bound);
      resolve_fields();
    }
    if (HasThreadBail()) {
      return;
    }
    if (program.traits_final) {
      settle();
      ActiveUnsettledInstances(program).push_back(name);
      if (ActiveInstanceNesting(program) == 0) {
        SettlePendingInstances(program);
        if (HasThreadBail()) {
          return;
        }
      }
    }
    guard.active = false;
  };
  if (structure) {
    auto made = std::make_unique<Structure>();
    auto& instance = *made;
    instance.name = structure->name;
    instance.module_name = structure->module_name;
    instance.span = structure->span;
    instance.public_symbol = structure->public_symbol;
    instance.annotations =
        structure->annotations;  // H3.1b: an instance keeps its layout
    instance.type = Type{name};
    instance.type.traits = std::make_shared<TypeTraits>();
    instance.type.traits->parametric = parametric;
    instance.type.traits->never_drops =
        program.is_lang_item(LangItem::Uninit, structure);
    instance.type.traits->interior_root =
        program.is_lang_item(LangItem::InteriorMut, structure);
    instance.type.traits->destructor = structure->destructor != nullptr;
    const bool keep_template_ref =
        structure->closure || structure->async_fn || parametric ||
        (structure->ref_struct && !TemplateStoresRefParam(*structure));
    instance.type.traits->borrows = keep_template_ref && structure->ref_struct;
    instance.ref_struct = keep_template_ref && structure->ref_struct;
    instance.closure = structure->closure;
    instance.closure_mutable = structure->closure_mutable;
    instance.closure_once = structure->closure_once;
    instance.instance_of = structure;
    instance.instance_args = std::move(args);
    instance.instance_depth = depth;
    instance.root_made = root_made;
    instance.non_root_used = !root_made;
    (*program.structures)[name] = &instance;
    program.structure_instances.push_back(std::move(made));
    build(
        instance.poisoned,
        [&] {
          const DeprecatedSuppressGuard dep_guard(true);
          if (structure->closure || structure->async_fn) {
            // d3 slice 7 (D755): a generic closure env has resolved field types
            // (no written syntax): substitute the template's parameters. R9 s5:
            // so has a generic async fn's operation (all its parameter types).
            const auto& bound_args = instance.instance_args;
            std::function<Type(const Type&)> map = [&](const Type& t) -> Type {
              if (HasThreadBail()) {
                return t;
              }
              if (t.form == Type::Parameter) {
                for (size_t i = 0; i < generics.size(); ++i) {
                  if (generics[i].name == t.name.str()) {
                    return bound_args[i];
                  }
                }
                return t;
              }
              if (!TypeMentionsParameter(t)) {
                return t;
              }
              if (t.form == Type::Named) {
                auto mapped = substitute_instance_type(program, t, map);
                if (HasThreadBail()) {
                  return t;
                }
                return mapped;
              }
              if (t.signature_leaf()) {  // H9.3d: a fn-type field keeps its
                                         // params
                auto mapped = t.map_signature(map);
                if (HasThreadBail()) {
                  return t;
                }
                return mapped;
              }
              auto element = map(*t.element);
              if (HasThreadBail()) {
                return t;
              }
              if (t.form == Type::Result) {
                auto err = map(*t.error);
                if (HasThreadBail()) {
                  return t;
                }
                return Type::result(std::move(element), std::move(err));
              }
              if (t.form == Type::Array) {
                return rebuild_array_type(std::move(element), t);
              }
              return Type::compose(t.form, std::move(element));
            };
            for (const auto& field : structure->fields) {
              auto mapped = map(field.type);
              if (HasThreadBail()) {
                return;
              }
              instance.fields.push_back(
                  {field.name, std::move(mapped), field.span,
                   field.public_symbol, field.package_only, field.doc,
                   field.annotations});
              instance.fields.back().has_default = field.has_default;
            }
            return;
          }
          const UninitLinearArrayScope uninit_scope(
              instance.type.traits->never_drops);
          for (size_t i = 0; i < structure->fields.size(); ++i) {
            const auto& field = structure->fields[i];
            auto resolved =
                ResolveType(program, *structure->generic_unit,
                            structure->written_fields.at(i), field.span);
            if (HasThreadBail()) {
              return;
            }
            // Match the declaration check after substitution. A generic result
            // may be void, but storing it in an ordinary struct field would
            // emit a store with no operand. Enum payloads such as Poll<void>
            // are separate.
            if (resolved.name == "void") {
              VoidResultUse::Fail(program, *structure->generic_unit->source,
                                  field.span, ValueRequirement::Field);
              return;
            }
            instance.fields.push_back({field.name, std::move(resolved),
                                       field.span, field.public_symbol,
                                       field.package_only, field.doc,
                                       field.annotations});
            instance.fields.back().has_default = field.has_default;
          }
          ComputeInstanceBorrows(instance);
        },
        [&] {
          instance.linear = structure->linear;
          settle_instance_traits(instance, false,
                                 program.strict_capability_promises);
        });
    if (HasThreadBail()) {
      return Type{};
    }
    CopyInstanceAnnotations(instance, *structure);
    return instance.type;
  }
  auto made = std::make_unique<Enumeration>();
  auto& instance = *made;
  instance.name = enumeration->name;
  instance.module_name = enumeration->module_name;
  instance.span = enumeration->span;
  instance.public_symbol = enumeration->public_symbol;
  instance.type = Type{name};
  instance.type.traits = std::make_shared<TypeTraits>();
  instance.type.traits->enumeration = true;
  instance.type.traits->parametric = parametric;
  instance.type.traits->destructor = enumeration->destructor != nullptr;
  const bool keep_template_ref =
      enumeration->ref_enum &&
      (parametric || !TemplateStoresRefParam(*enumeration));
  instance.type.traits->borrows = keep_template_ref;
  instance.ref_enum = keep_template_ref;
  instance.linear = enumeration->linear;
  instance.instance_of = enumeration;
  instance.instance_args = std::move(args);
  instance.instance_depth = depth;
  instance.root_made = root_made;
  instance.non_root_used = !root_made;
  (*program.enumerations)[name] = &instance;
  program.enumeration_instances.push_back(std::move(made));
  build(
      instance.poisoned,
      [&] {
        const DeprecatedSuppressGuard dep_guard(true);
        for (size_t v = 0; v < enumeration->variants.size(); ++v) {
          const auto& variant = enumeration->variants[v];
          Variant copy{
              variant.name,    variant.span,  {},
              variant.doc,     variant.wraps, variant.target_conditions,
              variant.inactive};
          for (size_t i = 0; i < variant.fields.size(); ++i) {
            const auto& field = variant.fields[i];
            auto resolved = ResolveType(program, *enumeration->generic_unit,
                                        enumeration->written_fields.at(v).at(i),
                                        field.span);
            if (HasThreadBail()) {
              return;
            }
            copy.fields.push_back({field.name, std::move(resolved), field.span,
                                   field.public_symbol, field.package_only,
                                   field.doc});
          }
          instance.variants.push_back(std::move(copy));
        }
        ComputeInstanceBorrows(instance);
      },
      [&] {
        settle_instance_traits(instance, program.strict_capability_promises);
      });
  if (HasThreadBail()) {
    return Type{};
  }
  CopyInstanceAnnotations(instance, *enumeration);
  return instance.type;
}

// L2.1 (D633): canonical structural anonymous tuple `(A, B, ...)`. Made on
// demand wherever a tuple type or literal is checked; identity is its element
// types (`name = "(A, B, ...)"`).
Type MakeTuple(Program& program, Unit* use, std::vector<Type> elements,
               Span span) {
  const EffectCaptureScope fx_scope(program);
  if (auto effect = fx_scope.Recorder()) {
    effect->Tuple(elements);
  }
  std::string name = "(";
  for (size_t i = 0; i < elements.size(); ++i) {
    if (i != 0) {
      name += ", ";
    }
    name += elements[i].name.str();
    append_parameter_key(name, elements[i]);
  }
  name += ')';
  if (auto existing = program.structures->find(name);
      existing != program.structures->end()) {
    if (existing->second->poisoned && !program.navigating) {
      RecordThreadPoisoned();
      return Type{};
    }
    const Unit* root_for_use =
        program.units.empty() ? nullptr : program.units[0].get();
    const Unit* cur_checking_unit = ActiveCheckingUnit(program);
    if (auto* ctx = active_body_ctx) {
      if (cur_checking_unit != nullptr && cur_checking_unit != root_for_use) {
        ctx->touched_non_root_structs.push_back(existing->second);
      }
      if (program.root_rechecking && !existing->second->root_made &&
          existing->second->type.traits &&
          existing->second->type.traits->parametric) {
        ctx->reclaim_failed = true;
      }
      return existing->second->type;
    }
    if (cur_checking_unit != nullptr && cur_checking_unit != root_for_use) {
      existing->second->non_root_used = true;
    }
    if (program.root_rechecking && !existing->second->root_made &&
        existing->second->type.traits &&
        existing->second->type.traits->parametric) {
      program.reclaim_failed = true;
    }
    return existing->second->type;
  }
  if (program.navigating) {
    RecordThreadPoisoned();
    return Type{};
  }
  const bool parametric = std::ranges::any_of(elements, TypeMentionsParameter);
  if (active_body_ctx && active_body_ctx->speculative) {
    if (!parametric) {
      DeferredInstanceRequest req;
      req.kind = DeferredInstanceRequest::Kind::kTuple;
      req.canonical_key = std::move(name);
      req.args = std::move(elements);
      req.use_span = span;
      DeferInstanceTask(std::move(req));
      return Type{};
    }
    DeferNonInstanceTask();
    return Type{};
  }
  Unit* owner =
      use ? use : (program.units.empty() ? nullptr : program.units[0].get());
  program.instance_name_bytes += name.size();
  if (program.instance_name_bytes > program.type_name_budget && owner) {
    RecordThreadStop(
        *owner->source, "E0002",
        "tuple type names exceed " +
            std::to_string(Program::type_name_bytes_per_source_byte) +
            " bytes per source byte (at least 64 MiB)",
        span);
    return Type{};
  }
  size_t depth = 0;
  for (const auto& elem : elements) {
    depth = std::max(depth, InstanceDepth(program, elem));
  }
  ++depth;
  if (depth > kGenericInstanceDepthLimit && owner) {
    RecordThreadStop(*owner->source, "E0002",
                     "tuple type nests more than " +
                         std::to_string(kGenericInstanceDepthLimit) +
                         " levels of generic type arguments",
                     span);
    return Type{};
  }
  const Unit* root = program.units.empty() ? nullptr : program.units[0].get();
  const bool root_made = !use || use == root || !program.checking_unit ||
                         program.checking_unit == root;
  const bool borrows = std::ranges::any_of(
      elements, [](const Type& e) { return e.contains_borrow(); });
  auto made = std::make_unique<Structure>();
  auto& instance = *made;
  instance.tuple = true;
  instance.name = name;
  instance.span = span;
  instance.public_symbol = true;
  instance.generic_unit = owner;
  instance.ref_struct = borrows;
  instance.instance_args = elements;
  instance.instance_depth = depth;
  instance.root_made = root_made;
  instance.non_root_used = !root_made;
  instance.fields.reserve(elements.size());
  for (size_t i = 0; i < elements.size(); ++i) {
    instance.fields.push_back(
        Field{std::to_string(i), elements[i], span, true});
  }
  instance.type = Type{name};
  instance.type.params =
      std::make_shared<const std::vector<Type>>(std::move(elements));
  instance.type.traits = std::make_shared<TypeTraits>();
  instance.type.traits->parametric = parametric;
  instance.type.traits->borrows = borrows;
  settle_fields(instance);
  (*program.structures)[name] = &instance;
  program.tuple_structures.push_back(std::move(made));
  if (program.traits_final) {
    program.unsettled_instances.push_back(name);
    if (program.instance_nesting == 0) {
      SettlePendingInstances(program);
      if (HasThreadBail()) {
        return Type{};
      }
    }
  }
  return instance.type;
}

}  // namespace Agni
