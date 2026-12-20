#include "ir/operand_text.h"

#include <string>

namespace crux::lowering {

std::string SlotName(int id) { return "%s" + std::to_string(id); }

}  // namespace crux::lowering
