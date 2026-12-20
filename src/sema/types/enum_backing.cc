#include "sema/types/enum_backing.h"

#include "model/declarations.h"
#include "model/program.h"
#include "model/type.h"

namespace Agni {

bool IsBackingInteger(const Type& t) {
  return t.form == Type::Named &&
         (t.name == "u8" || t.name == "i8" || t.name == "u16" ||
          t.name == "i16" || t.name == "u32" || t.name == "i32" ||
          t.name == "u64" || t.name == "i64");
}
const Enumeration* BackedEnumeration(const Program& program, const Type& t) {
  if (t.form != Type::Named || !program.enumerations || t.bits()) {
    return nullptr;
  }
  const auto found = program.enumerations->find(t.name.str());
  return found != program.enumerations->end() &&
                 found->second->has_backing_int()
             ? found->second
             : nullptr;
}

}  // namespace Agni
