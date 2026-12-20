#include "ir/operand_text.h"

#include <string>

namespace Agni::Lowering {

std::string SlotName(int id) { return "%s" + std::to_string(id); }

}  // namespace Agni::Lowering
