#ifndef AGNI_SRC_SEMA_GENERICS_PARAMETERS_H_
#define AGNI_SRC_SEMA_GENERICS_PARAMETERS_H_

#include <string>
#include <vector>

#include "source/Span.hpp"

namespace Agni {

struct Function;
struct GenericParam;
struct Source;
struct Type;
struct Unit;

bool TypeMentionsParameter(const Type& type);

// A parameter's spelling alone cannot distinguish two methods' V (only one
// may be Copy). Use the declaration site, even when a lifted closure or
// member inherits a parameter from its owner.
Type ScopedParameter(const Unit& unit, Span site, const std::string& name);
void RefuseMemberGenerics(Source& source,
                          const std::vector<GenericParam>& generics,
                          const char* kind);
void DeclareGenerics(const Unit& unit, Function& function);
bool DeclareTypeGenerics(const Unit& unit, std::vector<GenericParam>& generics,
                         bool allow_const = true);
bool ConstHeadParamMatches(const GenericParam& declaration,
                           const GenericParam& head);
void MergeOwnerBounds(const Function& function, const std::string& owner,
                      std::vector<GenericParam>& generics, Source* source);

// Substitution visits every parameter list, including unresolved shapes.
bool NeedsSubstitution(const Type& type);
}  // namespace Agni

#endif  // AGNI_SRC_SEMA_GENERICS_PARAMETERS_H_
