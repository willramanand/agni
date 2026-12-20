#pragma once

#include <string>

namespace Agni {

struct Program;
namespace lowering {
class IrTypes;
}
namespace const_eval {
struct Generics;
}

// Both the program and the layout cache must outlive these evaluation hooks.
const_eval::Generics ConstGenericsOf(Program& program, lowering::IrTypes& types,
                                     std::string site_module = {});

}  // namespace Agni
