#ifndef AGNI_SRC_SEMA_GENERICS_CONST_EVALUATION_H_
#define AGNI_SRC_SEMA_GENERICS_CONST_EVALUATION_H_

#include <string>

namespace crux {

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

}  // namespace crux

#endif  // AGNI_SRC_SEMA_GENERICS_CONST_EVALUATION_H_
