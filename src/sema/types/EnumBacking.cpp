#include "sema/types/EnumBacking.hpp"

#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"

namespace Agni
{

auto IsBackingInteger(const Type& t) -> bool
{
    return t.m_Form == Type::Form::Named &&
           (t.m_Name == "u8" || t.m_Name == "i8" || t.m_Name == "u16" || t.m_Name == "i16" || t.m_Name == "u32" ||
            t.m_Name == "i32" || t.m_Name == "u64" || t.m_Name == "i64");
}
auto BackedEnumeration(const Program& program, const Type& t) -> const Enumeration*
{
    if (t.m_Form != Type::Form::Named || !program.m_Enumerations || t.Bits())
    {
        return nullptr;
    }
    const auto k_Found = program.m_Enumerations->find(t.m_Name.Str());
    return k_Found != program.m_Enumerations->end() && k_Found->second->HasBackingInt() ? k_Found->second : nullptr;
}

} // namespace Agni
