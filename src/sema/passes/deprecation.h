#ifndef AGNI_SRC_SEMA_PASSES_DEPRECATION_H_
#define AGNI_SRC_SEMA_PASSES_DEPRECATION_H_

#include <cstddef>
#include <optional>
#include <string_view>
#include <vector>

#include "source/Span.hpp"
#include "syntax/Annotations.hpp"

namespace Agni {

struct BuiltinAnnotation;
struct Constant;
struct Enumeration;
struct GlobalDeclaration;
struct Program;
struct Source;
struct Structure;
struct Unit;

std::optional<Annotations::DeprecationInfo> FindDeprecation(
    const std::vector<BuiltinAnnotation>& annotations);
// The use site belongs to the active source buffer, which may be private
// to a body worker. Read declaration annotations from their defining unit.
void EmitDeprecationWarning(const Program& program, const Unit& unit,
                            Source& src, Span span, std::string_view item_name,
                            const Annotations::DeprecationInfo& info,
                            const void* decl_ptr);
void WarnVariantDeprecated(const Program& program, const Unit& unit, Source& s,
                           const Enumeration& enumeration, size_t variant_idx,
                           Span span);
void WarnConstantDeprecated(const Program& program, const Unit& unit, Source& s,
                            const Unit* owner, const Constant& c, Span span);
void WarnGlobalDeprecated(const Program& program, const Unit& unit, Source& s,
                          const GlobalDeclaration& g, Span span);
void WarnFieldDeprecated(const Program& program, const Unit& unit, Source& s,
                         const Structure& structure, size_t field_idx,
                         Span span);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_PASSES_DEPRECATION_H_
