#ifndef AGNI_SRC_SEMA_PASSES_C_SIGNATURES_H_
#define AGNI_SRC_SEMA_PASSES_C_SIGNATURES_H_

#include <vector>

#include "sema/passes/declaration_recovery.h"
#include "source/Span.hpp"
#include "target.hpp"

namespace Agni {

struct Function;
struct Program;
struct Source;
struct Type;
struct Unit;
[[nodiscard]] SemaBailKind CheckCallingConventionNonThrowing(
    const Program& program, Source& source, Agni::Abi abi, Span span);
void CheckCallingConvention(const Program& program, Source& source, Agni::Abi abi,
                            Span span);
bool CStorageFits(Program& program, Unit& unit, const Type& resolved,
                  const Type& written);
// Instantiations check each concrete element after substitution.
[[nodiscard]] SemaBailKind CheckCSignatureType(Program& program, Unit& unit,
                                               Agni::Abi abi,
                                               const Type& resolved,
                                               const Type& spelled, Span span,
                                               bool result);
// Written types are parameter spellings followed by the result, before
// resolution.
[[nodiscard]] SemaBailKind CheckCSignature(Program& program, Unit& unit,
                                           const Function& f,
                                           const std::vector<Type>& written);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_PASSES_C_SIGNATURES_H_
