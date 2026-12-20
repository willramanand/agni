#pragma once

namespace crux
{

struct Program;
struct Unit;
// Verify explicit Copy and Plain promises in declaration order.
void CheckCapabilityPromises(const Program& program, const Unit& unit);
// Report missing public promises only when the caller enables the preview.
void PreviewCapabilityPromises(const Program& program);

} // namespace crux
