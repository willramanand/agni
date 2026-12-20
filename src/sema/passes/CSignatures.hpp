#pragma once

#include <vector>

#include "sema/passes/DeclarationRecovery.hpp"
#include "source/Span.hpp"
#include "target.hpp"

namespace Agni
{

struct Function;
struct Program;
struct Source;
struct Type;
struct Unit;
[[nodiscard]]
auto CheckCallingConventionNonThrowing(const Program& program, Source& source, Agni::Abi abi, Span span)
    -> SemaBailKind;
void CheckCallingConvention(const Program& program, Source& source, Agni::Abi abi, Span span);
auto CStorageFits(Program& program, Unit& unit, const Type& resolved, const Type& written) -> bool;
// Instantiations check each concrete element after substitution.
[[nodiscard]]
auto CheckCSignatureType(Program& program, Unit& unit, Agni::Abi abi, const Type& resolved, const Type& spelled,
                         Span span, bool result) -> SemaBailKind;
// Written types are parameter spellings followed by the result, before
// resolution.
[[nodiscard]]
auto CheckCSignature(Program& program, Unit& unit, const Function& f, const std::vector<Type>& written) -> SemaBailKind;

} // namespace Agni
