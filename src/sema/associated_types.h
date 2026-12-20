#ifndef AGNI_SRC_SEMA_ASSOCIATED_TYPES_H_
#define AGNI_SRC_SEMA_ASSOCIATED_TYPES_H_

#include <optional>
#include <string>
#include <utility>

#include "model/Type.hpp"

namespace Agni {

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
Type projection_type(const Type& parameter, const std::string& name,
                     bool borrows = false, bool copies = false,
                     bool plain = false, bool share = false,
                     bool transfer = false, bool reload_safe = false);
// RF2.d.7 (F-049): whether associated type `a` is written `type Name: Copy` /
// `Plain` (markers are builtin names, so this needs no resolved bound).
bool associated_copies(const AssociatedType& a);
std::optional<std::pair<std::string, std::string>> projection_parts(
    const Type& t);
Type project_associated(Program& program, const GenericParam& parameter,
                        const Type& argument, const Type& projection);
// R4-2 (D1014): E0414 text when `projected` (= `argument`'s associated type
// `name` through a bound of `parameter`) misses that associated type's
// interface bound; empty when met or still generic. The clone pass checks
// definitions whose bound was undecidable (`type Box.Dev = T;`).
std::string associated_bound_miss(Program& program,
                                  const GenericParam& parameter,
                                  const Type& argument, const std::string& name,
                                  const Type& projected);

// Revisit instances created before their declarations' conformances were known.
void ReprojectInstanceFields(Program& program);
// The first marker the concrete associated type fails, or nullptr.
const char* AssociatedMarkerMiss(const Program& program,
                                 const GenericParam& bound, const Type& type);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_ASSOCIATED_TYPES_H_
