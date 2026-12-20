#include "sema/generics/StructuralBounds.hpp"

#include <algorithm>
#include <string>

#include "diagnostics/Recovery.hpp"
#include "language/Capabilities.hpp"
#include "model/GenericParam.hpp"
#include "model/Type.hpp"
#include "sema/generics/Parameters.hpp"
#include "source/SourceFile.hpp"

namespace Agni {

bool ReadsNominalCopy(const Type& type) {
  const auto* part = &type;
  while (true) {
    switch (StorageRule(part->m_Form)) {
      case StorageRule::Nominal:
        return part->m_Traits != nullptr;
      case StorageRule::Element:
        part = part->m_Element.get();
        break;
      case StorageRule::Both:
        if (ReadsNominalCopy(*part->m_Element)) {
          return true;
        }
        part = part->m_Error.get();
        break;
      default:
        return false;
    }
  }
}

bool ReadsNominalPlain(const Type& type) {
  const auto* part = &type;
  while (part) {
    if (part->m_Form == Type::Form::Named) {
      return part->m_Traits != nullptr;
    }
    if (part->m_Form == Type::Form::Array) {
      part = part->m_Element.get();
      continue;
    }
    return false;
  }
  return false;
}

bool ReadsNominalMarker(const Type& type) {
  switch (CapLeafRule(type.m_Form)) {
    case CapLeafRule::Nominal:
      return type.m_Traits != nullptr;
    case CapLeafRule::Optional:
    case CapLeafRule::Array:
    case CapLeafRule::Owner:
    case CapLeafRule::SharedRef:
    case CapLeafRule::MutRef:
      return type.m_Element && ReadsNominalMarker(*type.m_Element);
    case CapLeafRule::Result:
      return (type.m_Element && ReadsNominalMarker(*type.m_Element)) ||
             (type.m_Error && ReadsNominalMarker(*type.m_Error));
    case CapLeafRule::Tuple:
      return type.m_Params &&
             std::ranges::any_of(*type.m_Params, [](const Type& p) {
               return ReadsNominalMarker(p);
             });
    default:
      return false;
  }
}

bool ReadsNominalReloadSafe(const Type& type) {
  switch (CapLeafRule(type.m_Form)) {
    case CapLeafRule::Nominal:
      return type.m_Traits != nullptr;
    case CapLeafRule::Optional:
    case CapLeafRule::Array:
    case CapLeafRule::Owner:
      return type.m_Element && ReadsNominalReloadSafe(*type.m_Element);
    case CapLeafRule::Result:
      return (type.m_Element && ReadsNominalReloadSafe(*type.m_Element)) ||
             (type.m_Error && ReadsNominalReloadSafe(*type.m_Error));
    case CapLeafRule::Tuple:
      return type.m_Params &&
             std::ranges::any_of(*type.m_Params, [](const Type& p) {
               return ReadsNominalReloadSafe(p);
             });
    default:
      return false;
  }
}

bool SatisfiesNoDrop(const Type& t, const GenericParam* declared) {
  if (declared) {
    return declared->m_NoDropBound || declared->m_PlainBound ||
           declared->m_CopyBound;
  }
  if (t.NeedsCleanup()) {
    return false;
  }
  return t.Copyable() || !TypeMentionsParameter(t);
}
bool SatisfiesOwned(const Type& t, const GenericParam* declared) {
  if (declared) {
    return declared->m_OwnedBound || declared->m_PlainBound ||
           (!declared->m_Ref &&
            (!declared->m_FnSignature || declared->m_TransferBound));
  }
  return !t.ContainsBorrow() && !t.RefStruct();
}
bool TryStructuralBound(Source& source, GenericParam& p,
                        const std::string& path, bool shadowed) {
  if ((path != "NoDrop" && path != "Owned") || shadowed) {
    return false;
  }
  bool& flag = path == "NoDrop" ? p.m_NoDropBound : p.m_OwnedBound;
  if (flag) {
    RecordThreadStop(source, "E0101", "duplicate bound '" + path + "'", p.m_Span);
    return true;
  }
  flag = true;
  if (p.m_OwnedBound && p.m_Ref) {
    RecordThreadStop(source, "E0102",
                     "type parameter '" + p.m_Name +
                         "' cannot have both `<ref>` and `: Owned` (Owned "
                         "rejects borrowed types)",
                     p.m_Span);
    return true;
  }
  return true;
}

}  // namespace Agni
