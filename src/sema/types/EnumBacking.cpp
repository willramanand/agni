#include "sema/types/EnumBacking.hpp"

#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"

namespace Agni {

bool IsBackingInteger(const Type& t) {
  return t.m_Form == Type::Form::Named &&
         (t.m_Name == "u8" || t.m_Name == "i8" || t.m_Name == "u16" ||
          t.m_Name == "i16" || t.m_Name == "u32" || t.m_Name == "i32" ||
          t.m_Name == "u64" || t.m_Name == "i64");
}
const Enumeration* BackedEnumeration(const Program& program, const Type& t) {
  if (t.m_Form != Type::Form::Named || !program.m_Enumerations || t.Bits()) {
    return nullptr;
  }
  const auto found = program.m_Enumerations->find(t.m_Name.Str());
  return found != program.m_Enumerations->end() &&
                 found->second->HasBackingInt()
             ? found->second
             : nullptr;
}

}  // namespace Agni
