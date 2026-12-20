#pragma once

#include <string>

namespace Agni
{

struct GenericParam;
struct Source;
struct Type;

// An argument depending on unfinished nominal traits must be revisited once
// its instances settle. The allowed wrappers differ for each obligation.
auto ReadsNominalCopy(const Type& type) -> bool;
auto ReadsNominalPlain(const Type& type) -> bool;
auto ReadsNominalMarker(const Type& type) -> bool;
auto ReadsNominalReloadSafe(const Type& type) -> bool;

auto SatisfiesNoDrop(const Type& type, const GenericParam* declared) -> bool;
auto SatisfiesOwned(const Type& type, const GenericParam* declared) -> bool;
auto TryStructuralBound(Source& source, GenericParam& parameter, const std::string& path, bool shadowed) -> bool;

} // namespace Agni
