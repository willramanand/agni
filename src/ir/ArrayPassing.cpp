#include "ir/ArrayPassing.hpp"
#include "base/StringHash.hpp"
#include "ir/RecordLayout.hpp"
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
        if (type.m_Form == Type::Form::Array)
        {
            return true;
        }
        if (type.Reference() || type.m_Form == Type::Form::Owner || type.Pointer())
        {
            return false;
        }
        if ((type.m_Element && Contains(*type.m_Element)) || (type.m_Error && Contains(*type.m_Error)))
        {
            return true;
        }
        if (type.m_Form != Type::Form::Named || type.Bits())
        {
            return false;
        }
        return Nominal(type.m_Name.Str(), type.m_Traits && type.m_Traits->m_Enumeration);
    }

    bool Nominal(const std::string& name, bool enumeration) const
    {
        if (m_Program.m_TraitsFinal)
        {
            const auto& memo = *m_Program.m_NominalContainsArray;
            if (auto hit = memo.find(name); hit != memo.end())
            {
                return hit->second;
            }
        }

        bool foundArray = false;
        if (enumeration)
        {
            for (const auto& variant : m_Program.m_Enumerations->at(name)->m_Variants)
            {
                for (const auto& field : variant.m_Fields)
                {
                    foundArray = foundArray || Contains(field.m_Type);
                }
            }
        }
        else if (auto found = m_Program.m_Structures->find(name); found != m_Program.m_Structures->end())
        {
            // Packed layouts, bitfields and C unions have byte-storage bodies with
            // no typed leaves. The ABI passes them indirectly just like arrays.
            const auto& record = *found->second;
            foundArray = Layout::PackedCap(record.m_Annotations) != 0 || record.m_CUnion || Layout::HasBitfields(record);
            for (const auto& field : record.m_Fields)
            {
                foundArray = foundArray || Contains(field.m_Type);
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
    if (!program.m_TraitsFinal)
    {
        return;
    }
    const ArrayPassing k_Passing(program, program.m_NominalContainsArray.get());
    for (const auto& entry : *program.m_Enumerations)
    {
        k_Passing.Nominal(entry.first, true);
    }
    for (const auto& entry : *program.m_Structures)
    {
        k_Passing.Nominal(entry.first, false);
    }
}

bool ContainsArray(const Program& program, const Type& type)
{
    return ArrayPassing(program, nullptr).Contains(type);
}
} // namespace Agni
