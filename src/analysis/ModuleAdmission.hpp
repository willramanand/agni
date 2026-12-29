#pragma once

namespace Agni
{

struct Unit;

// Enforce shipped-only declarations for both initial loads and rechecks.
// Returns false after recording a diagnostic on `unit.source`.
[[nodiscard]]
auto RefuseStdOnly(const Unit& unit) -> bool;

} // namespace Agni
