#include "ir/ArrayPassing.hpp"
#include "base/StringHash.hpp"
#include "ir/record_layout.h"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/TypeName.hpp"
#include <string>

namespace Agni
{
namespace
{

class ArrayPassing
{
public:
    ArrayPassing(const Program& program, StringUnorderedMap<bool>* fill) : m_Program(program), m_Fill(fill)
    {
    }

    bool Contains(const Type& type) const
    {
        if (type.form == Type::Array)
        {
            return true;
        }
        if (type.reference() || type.form == Type::Owner || type.pointer())
        {
            return false;
        }
        if ((type.element && Contains(*type.element)) || (type.error && Contains(*type.error)))
        {
            return true;
        }
        if (type.form != Type::Named || type.bits())
        {
            return false;
        }
        return Nominal(type.name.str(), type.traits && type.traits->enumeration);
    }

    bool Nominal(const std::string& name, bool enumeration) const
    {
        if (m_Program.traits_final)
        {
            const auto& memo = *m_Program.nominal_contains_array;
            if (auto hit = memo.find(name); hit != memo.end())
            {
                return hit->second;
            }
        }

        bool foundArray = false;
        if (enumeration)
        {
            for (const auto& variant : m_Program.enumerations->at(name)->variants)
            {
                for (const auto& field : variant.fields)
                {
                    foundArray = foundArray || Contains(field.type);
                }
            }
        }
        else if (auto found = m_Program.structures->find(name); found != m_Program.structures->end())
        {
            // Packed layouts, bitfields and C unions have byte-storage bodies with
            // no typed leaves. The ABI passes them indirectly just like arrays.
            const auto& record = *found->second;
            foundArray = layout::PackedCap(record.annotations) != 0 || record.c_union || layout::HasBitfields(record);
            for (const auto& field : record.fields)
            {
                foundArray = foundArray || Contains(field.type);
            }
        }
        else
        {
            return false;
        }

        if (m_Fill)
        {
            m_Fill->emplace(name, foundArray);
        }
        return foundArray;
    }

private:
    const Program& m_Program;
    StringUnorderedMap<bool>* m_Fill;
};

} // namespace

void SettleLoweringMemos(const Program& program)
{
    if (!program.traits_final)
    {
        return;
    }
    const ArrayPassing k_Passing(program, program.nominal_contains_array.get());
    for (const auto& entry : *program.enumerations)
    {
        k_Passing.Nominal(entry.first, true);
    }
    for (const auto& entry : *program.structures)
    {
        k_Passing.Nominal(entry.first, false);
    }
}

bool ContainsArray(const Program& program, const Type& type)
{
    return ArrayPassing(program, nullptr).Contains(type);
}
} // namespace Agni
