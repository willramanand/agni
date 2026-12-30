#pragma once

#include <string>

namespace Agni
{

struct Program;
namespace Lowering
{
class IrTypes;
}
namespace ConstEval
{
struct Generics;
}

// Both the program and the layout cache must outlive these evaluation hooks.
auto ConstGenericsOf(Program& program, Lowering::IrTypes& types, std::string siteModule = {}) -> ConstEval::Generics;

} // namespace Agni
