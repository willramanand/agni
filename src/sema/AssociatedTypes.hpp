#pragma once

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "model/Type.hpp"

namespace Agni
{

struct AssociatedType;
struct GenericParam;
struct Program;
// R4c c5 slice 2 (D475): `T.Name` inside a generic fn is an opaque projection
// leaf (Type::Form::Parameter named "T.Name"); `projection_parts` splits one into (T,
// Name) (nullopt for a plain parameter). `project_associated` maps it for T
// bound to `argument`: the impl's associated type for a concrete argument, a
// projection of a parameter argument (a generic body calling another), else the
// projection unchanged (the bound check reports). DF.3b (D124): a projection of
// a `ref type` carries an opaque loan set (like `<ref T>`). RF2.d.7 (F-049):
// `copies` = the associated type is bounded `Copy` / `Plain` (copyable leaf).
auto ProjectionType(const Type& parameter, const std::string& name, bool borrows = false, bool copies = false,
                    bool plain = false, bool share = false, bool transfer = false, bool reloadSafe = false) -> Type;
// RF2.d.7 (F-049): whether associated type `a` is written `type Name: Copy` /
// `Plain` (markers are builtin names, so this needs no resolved bound).
auto AssociatedCopies(const AssociatedType& a) -> bool;
auto ProjectionParts(const Type& t) -> std::optional<std::pair<std::string, std::string>>;
auto ProjectAssociated(Program& program, const GenericParam& parameter, const Type& argument, const Type& projection,
                       const std::vector<GenericParam>* envParams = nullptr, const std::vector<Type>* envArgs = nullptr)
    -> Type;
// R4-2 (D1014): E0414 text when `projected` (= `argument`'s associated type
// `name` through a bound of `parameter`) misses that associated type's
// interface bound; empty when met or still generic. The clone pass checks
// definitions whose bound was undecidable (`type Box.Dev = T;`).
auto AssociatedBoundMiss(Program& program, const GenericParam& parameter, const Type& argument, const std::string& name,
                         const Type& projected, const std::vector<GenericParam>* envParams = nullptr,
                         const std::vector<Type>* envArgs = nullptr) -> std::string;

// Revisit instances created before their declarations' conformances were known.
void ReprojectInstanceFields(Program& program);
// The first marker the concrete associated type fails, or nullptr.
auto AssociatedMarkerMiss(const Program& program, const GenericParam& bound, const Type& t) -> const char*;

} // namespace Agni
