#pragma once

namespace crux
{

struct Program;
struct Function;
struct Unit;
void ResolveDestructor(Program& program, Unit& unit, Function& f);
void ResolveMethod(Program& program, Unit& unit, Function& f);

} // namespace crux
