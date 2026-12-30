#include "ir/OperandText.hpp"

#include <string>

namespace Agni::Lowering
{

auto SlotName(int id) -> std::string
{
    return "%s" + std::to_string(id);
}

} // namespace Agni::Lowering
