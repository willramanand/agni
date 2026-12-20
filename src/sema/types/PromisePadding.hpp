#pragma once

#include <string>

namespace Agni
{

struct Program;
struct Structure;
// Return the first padding failure for the candidate parameter layouts,
// or an empty string if all probes passed.
auto GenericPlainPaddingReason(const Program& program, const Structure& decl) -> std::string;

} // namespace Agni
