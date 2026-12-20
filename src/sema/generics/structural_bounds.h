#ifndef AGNI_SRC_SEMA_GENERICS_STRUCTURAL_BOUNDS_H_
#define AGNI_SRC_SEMA_GENERICS_STRUCTURAL_BOUNDS_H_

#include <string>

namespace crux {

struct GenericParam;
struct Source;
struct Type;

// An argument depending on unfinished nominal traits must be revisited once
// its instances settle. The allowed wrappers differ for each obligation.
bool ReadsNominalCopy(const Type& type);
bool ReadsNominalPlain(const Type& type);
bool ReadsNominalMarker(const Type& type);
bool ReadsNominalReloadSafe(const Type& type);

bool SatisfiesNoDrop(const Type& type, const GenericParam* declared);
bool SatisfiesOwned(const Type& type, const GenericParam* declared);
bool TryStructuralBound(Source& source, GenericParam& parameter,
                        const std::string& path, bool shadowed);

}  // namespace crux

#endif  // AGNI_SRC_SEMA_GENERICS_STRUCTURAL_BOUNDS_H_
