#pragma once

#include <string>
#include <vector>

#include "source/Span.hpp"

namespace Agni
{

struct Function;
struct GenericParam;
struct Source;
struct Type;
struct Unit;

auto TypeMentionsParameter(const Type& t) -> bool;

// A parameter's spelling alone cannot distinguish two methods' V (only one
// may be Copy). Use the declaration site, even when a lifted closure or
// member inherits a parameter from its owner.
auto ScopedParameter(const Unit& unit, Span site, const std::string& name) -> Type;
void RefuseMemberGenerics(Source& source, const std::vector<GenericParam>& generics, const char* kind);
void DeclareGenerics(const Unit& unit, Function& f);
auto DeclareTypeGenerics(const Unit& unit, std::vector<GenericParam>& generics, bool allowConst = true) -> bool;
auto ConstHeadParamMatches(const GenericParam& decl, const GenericParam& head) -> bool;
void MergeOwnerBounds(const Function& f, const std::string& owner, std::vector<GenericParam>& generics, Source* source);

// Substitution visits every parameter list, including unresolved shapes.
auto NeedsSubstitution(const Type& t) -> bool;
} // namespace Agni
