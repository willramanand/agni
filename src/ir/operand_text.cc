#include "ir/operand_text.h"

#include <string>

namespace Agni::lowering {

std::string SlotName(int id) { return "%s" + std::to_string(id); }

}  // namespace Agni::lowering
