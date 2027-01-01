#pragma once

#include <cstddef>
#include <string>

#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"

namespace Agni
{

// Shared by substitution, expression rechecks and replay.
auto MaxSymbolInFn(const Function& fn) -> int;
auto MaxSymbolInFnWithVisits(const Function& fn, size_t& visits) -> int;
auto CanQueryStorageLayout(const Program& program, const Type& type, int depth = 0) -> bool;
auto RecheckMode() -> const std::string&;
auto RecheckDisabled() -> bool;

} // namespace Agni
