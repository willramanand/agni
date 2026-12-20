#include "sema/generics/structural_bounds.h"

#include <algorithm>
#include <string>

#include "diagnostics/Recovery.hpp"
#include "language/Capabilities.hpp"
#include "model/GenericParam.hpp"
#include "model/Type.hpp"
#include "sema/generics/parameters.h"
#include "source/SourceFile.hpp"

namespace Agni {

bool ReadsNominalCopy(const Type& type) {
  const auto* part = &type;
  while (true) {
    switch (storage_rule(part->form)) {
      case StorageRule::Nominal:
        return part->traits != nullptr;
      case StorageRule::Element:
        part = part->element.get();
        break;
      case StorageRule::Both:
        if (ReadsNominalCopy(*part->element)) {
          return true;
        }
        part = part->error.get();
        break;
      default:
        return false;
    }
  }
}

bool ReadsNominalPlain(const Type& type) {
  const auto* part = &type;
  while (part) {
    if (part->form == Type::Named) {
      return part->traits != nullptr;
    }
    if (part->form == Type::Array) {
      part = part->element.get();
      continue;
    }
    return false;
  }
  return false;
}

bool ReadsNominalMarker(const Type& type) {
  switch (cap_leaf_rule(type.form)) {
    case CapLeafRule::Nominal:
      return type.traits != nullptr;
    case CapLeafRule::Optional:
    case CapLeafRule::Array:
    case CapLeafRule::Owner:
    case CapLeafRule::SharedRef:
    case CapLeafRule::MutRef:
      return type.element && ReadsNominalMarker(*type.element);
    case CapLeafRule::Result:
      return (type.element && ReadsNominalMarker(*type.element)) ||
             (type.error && ReadsNominalMarker(*type.error));
    case CapLeafRule::Tuple:
      return type.params &&
             std::ranges::any_of(*type.params, [](const Type& p) {
               return ReadsNominalMarker(p);
             });
    default:
      return false;
  }
}

bool ReadsNominalReloadSafe(const Type& type) {
  switch (cap_leaf_rule(type.form)) {
    case CapLeafRule::Nominal:
      return type.traits != nullptr;
    case CapLeafRule::Optional:
    case CapLeafRule::Array:
    case CapLeafRule::Owner:
      return type.element && ReadsNominalReloadSafe(*type.element);
    case CapLeafRule::Result:
      return (type.element && ReadsNominalReloadSafe(*type.element)) ||
             (type.error && ReadsNominalReloadSafe(*type.error));
    case CapLeafRule::Tuple:
      return type.params &&
             std::ranges::any_of(*type.params, [](const Type& p) {
               return ReadsNominalReloadSafe(p);
             });
    default:
      return false;
  }
}

bool SatisfiesNoDrop(const Type& t, const GenericParam* declared) {
  if (declared) {
    return declared->no_drop_bound || declared->plain_bound ||
           declared->copy_bound;
  }
  if (t.needs_cleanup()) {
    return false;
  }
  return t.copyable() || !TypeMentionsParameter(t);
}
bool SatisfiesOwned(const Type& t, const GenericParam* declared) {
  if (declared) {
    return declared->owned_bound || declared->plain_bound ||
           (!declared->ref &&
            (!declared->fn_signature || declared->transfer_bound));
  }
  return !t.contains_borrow() && !t.ref_struct();
}
bool TryStructuralBound(Source& source, GenericParam& p,
                        const std::string& path, bool shadowed) {
  if ((path != "NoDrop" && path != "Owned") || shadowed) {
    return false;
  }
  bool& flag = path == "NoDrop" ? p.no_drop_bound : p.owned_bound;
  if (flag) {
    RecordThreadStop(source, "E0101", "duplicate bound '" + path + "'", p.span);
    return true;
  }
  flag = true;
  if (p.owned_bound && p.ref) {
    RecordThreadStop(source, "E0102",
                     "type parameter '" + p.name +
                         "' cannot have both `<ref>` and `: Owned` (Owned "
                         "rejects borrowed types)",
                     p.span);
    return true;
  }
  return true;
}

}  // namespace Agni
