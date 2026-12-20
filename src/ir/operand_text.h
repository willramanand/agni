#ifndef AGNI_SRC_IR_OPERAND_TEXT_H_
#define AGNI_SRC_IR_OPERAND_TEXT_H_

#include <string>

#include "model/wide_constant.h"

namespace crux::lowering {

// Canonical LLVM decimal spelling for checked integer constants.
std::string IntegerText(Wide n);
std::string SlotName(int id);

}  // namespace crux::lowering

#endif  // AGNI_SRC_IR_OPERAND_TEXT_H_
