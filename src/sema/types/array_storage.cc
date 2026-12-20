#include "sema/types/array_storage.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include "diagnostics/Recovery.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/TypeFacts.hpp"
#include "sema/body/worker_context.h"
#include "sema/types/facts.h"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni {

namespace {
// DF.1a (D-DF8): whether `type` is, or by value holds, a `<linear T>` parameter
// of the body being checked: through optional / result / array wrappers and the
// fields of a generic struct or enum instance (the walk of the checker's
// holds_linear; `seen` stops recursive instances). A parameter-free type
// answers from its memoized TypeFacts; a type naming a parameter is walked each
// time, since the same spelling `T` names other parameters elsewhere.
bool HoldsLinearParameter(
    const Program& program, const Type& type,
    std::optional<std::unordered_set<std::string_view>>& seen) {
  if (type.pointer() || type.reference() || type.signature_leaf()) {
    return false;
  }
  if (program.type_facts) {
    // O(1) per distinct parameter-free type (its facts do not depend on the
    // body being checked): Type::contains_linear walks the whole element chain,
    // and ValidateArrayStorage asks this per level of a deep alias (D^3
    // otherwise). Past that, the walk below only finds a parameter or a
    // parametric instance.
    TypeFacts ephemeral;
    const auto& facts = LookupTypeFacts(program, type, ephemeral);
    if (facts.parameter_free) {
      return facts.caps
          .m_Linear;  // DF.4a: a `linear struct` value (or one holding it)
    }
  }
  if (type.contains_linear()) {
    return true;  // DF.4a: a `linear struct` value (or one holding it)
  }
  if (type.form == Type::Parameter) {
    const auto* active_params = ActiveTypeParameters(program);
    return active_params &&
           std::ranges::any_of(
               *active_params, [&](const GenericParam& parameter) {
                 return (parameter.linear || parameter.linear_bound) &&
                        parameter.type == type;
               });
  }
  if ((type.element && HoldsLinearParameter(program, *type.element, seen)) ||
      (type.error && HoldsLinearParameter(program, *type.error, seen))) {
    return true;
  }
  if (type.form != Type::Named || !type.traits || !type.traits->parametric ||
      type.traits->never_drops) {
    return false;
  }
  if (!seen) {
    seen.emplace();
  }
  if (!seen->insert(type.name.str()).second) {
    return false;
  }
  // D869: a `<linear T>` argument makes the instance linear, field or no field.
  const auto linear_argument = [&](const auto& instance) {
    if (!instance.instance_of) {
      return false;
    }
    const auto& declared = instance.instance_of->generics;
    for (size_t i = 0; i < declared.size() && i < instance.instance_args.size();
         ++i) {
      if (declared[i].linear &&
          HoldsLinearParameter(program, instance.instance_args[i], seen)) {
        return true;
      }
    }
    return false;
  };
  if (program.structures) {
    if (auto structure = program.structures->find(type.name);
        structure != program.structures->end()) {
      // Only capture fields own values in a generated closure.
      if (!structure->second->closure && linear_argument(*structure->second)) {
        return true;
      }
      for (const auto& field : structure->second->fields) {
        if (HoldsLinearParameter(program, field.type, seen)) {
          return true;
        }
      }
    }
  }
  if (program.enumerations) {
    if (auto enumeration = program.enumerations->find(type.name);
        enumeration != program.enumerations->end()) {
      if (linear_argument(*enumeration->second)) {
        return true;
      }
      for (const auto& variant : enumeration->second->variants) {
        for (const auto& field : variant.fields) {
          if (HoldsLinearParameter(program, field.type, seen)) {
            return true;
          }
        }
      }
    }
  }
  return false;
}
}  // namespace
bool HoldsLinearParameter(const Program& program, const Type& type) {
  std::optional<std::unordered_set<std::string_view>> seen;
  return HoldsLinearParameter(program, type, seen);
}
// E0901 for an array whose element holds a `<linear T>` parameter, anywhere
// inside `type`.
void RejectLinearArrays(const Program& program, Source& source,
                        const Type& type, Span span) {
  if (!UninitLinearArrayScope::Enabled() && type.form == Type::Array &&
      HoldsLinearParameter(program, *type.element)) {
    RecordThreadStop(source, "E0901",
                     "arrays of linear elements are not implemented yet", span);
    return;
  }
  if (type.element) {
    RejectLinearArrays(program, source, *type.element, span);
    if (HasThreadBail()) {
      return;
    }
  }
  if (type.error) {
    RejectLinearArrays(program, source, *type.error, span);
  }
}
namespace {
// A result belongs at its handling site, never in an indexed slot (D-DF8).
void CheckArrayResult(const Program& program, Source& source, const Type& type,
                      Span span) {
  if (!active_body_ctx && !program.type_facts) {
    program.type_facts =
        std::make_unique<std::unordered_map<uint64_t, TypeFacts>>();
  }
  TypeFacts ephemeral;
  if (LookupTypeFacts(program, *type.element, ephemeral).caps.m_Results) {
    RecordThreadStop(source, "E0301",
                     "an array element cannot hold a result: handle each "
                     "result where it is made",
                     span);
    return;
  }
}

}  // namespace
// Signature instances already have layouts. Check just the Result rule
// on their substituted fields, following the same wrappers as storage
// validation. Each nominal record is visited separately, never through
// a recursive owner.
void CheckFieldArrays(const Program& program, Source& source, const Type& type,
                      Span span) {
  for (const Type* part = &type; part; part = part->element.get()) {
    if (part->form == Type::Array) {
      CheckArrayResult(program, source, *part, span);
      if (HasThreadBail()) {
        return;
      }
    }
    if (part->error) {
      CheckFieldArrays(program, source, *part->error, span);
      if (HasThreadBail()) {
        return;
      }
    }
  }
}

// Trait-dependent array checks run once nominal traits are settled.
// Memoized per distinct type: a type that passed once is not walked again.
void ValidateArrayStorage(const Program& program, Source& source,
                          const Type& type, Span span) {
  if (!active_body_ctx && !program.type_facts) {
    program.type_facts =
        std::make_unique<std::unordered_map<uint64_t, TypeFacts>>();
  }
  if (!UninitLinearArrayScope::Enabled() && type.form == Type::Array &&
      HoldsLinearParameter(program, *type.element)) {
    RecordThreadStop(source, "E0901",
                     "arrays of linear elements are not implemented yet", span);
    return;
  }
  // DF.1b: a view of any other element type is allowed; the per-name memo below
  // would skip the referent array (`Slice<T>` names every `T`), so check it
  // here.
  if (type.slice() && HoldsLinearParameter(program, *type.element->element)) {
    RecordThreadStop(source, "E0901",
                     "views of linear elements are not implemented yet", span);
    return;
  }
  TypeFacts ephemeral;
  auto& facts = LookupTypeFacts(program, type, ephemeral);
  if (facts.storage_valid) {
    return;
  }
  if (type.form == Type::Array) {
    CheckArrayResult(program, source, type, span);
    if (HasThreadBail()) {
      return;
    }
  }
  if (type.element) {
    ValidateArrayStorage(program, source, *type.element, span);
    if (HasThreadBail()) {
      return;
    }
  }
  if (type.error) {
    ValidateArrayStorage(program, source, *type.error, span);
    if (HasThreadBail()) {
      return;
    }
  }
  if (!type.reference() && type.form != Type::Owner &&
      MemoizedLayout(program, type).size > storage_limit) {
    RecordThreadStop(source, "E0002",
                     "implementation limit: a value may occupy at most 1 MiB (" +
                         std::to_string(storage_limit) + " bytes)",
                     span);
    return;
  }
  if (!UninitLinearArrayScope::Enabled()) {
    facts.storage_valid =
        true;  // unordered_map references survive the rehashes above
  }
}

}  // namespace Agni
