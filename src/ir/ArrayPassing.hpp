#pragma once

namespace Agni
{
struct Program;
struct Type;

// Populate the nominal passing facts once per checked program, before any
// lowering worker starts. Only this coordinator step writes the shared memo.
void SettleLoweringMemos(const Program& program);

// Whether the ABI must move this value through memory. Includes arrays,
// packed records, bitfields and C unions. Never writes through the program.
auto ContainsArray(const Program& program, const Type& type) -> bool;
} // namespace Agni
