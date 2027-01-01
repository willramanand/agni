#include "ir/ArrayPassing.hpp"
#include "base/StringHash.hpp"
#include "ir/RecordLayout.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/TypeName.hpp"
#include <string>
#include <string_view>
#include <unordered_set>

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

    [[nodiscard]]
    auto Contains(const Type& type, bool& hitCycle) const -> bool
    {
        constexpr uint64_t k_WideSimdLimit = 16;
        if (type.m_Form == Type::Form::Array || (type.Simd() && SimdLayout(type).m_Size > k_WideSimdLimit))
        {
            return true;
        }
        if (type.Reference() || type.m_Form == Type::Form::Owner || type.Pointer() || type.FnPointer())
        {
            return false;
        }
        if ((type.m_Element && Contains(*type.m_Element, hitCycle)) ||
            (type.m_Error && Contains(*type.m_Error, hitCycle)))
        {
            return true;
        }
        if (type.m_Form != Type::Form::Named || type.Bits())
        {
            return false;
        }
        return Nominal(type.m_Name.Str(), type.m_Traits && type.m_Traits->m_Enumeration, hitCycle);
    }

    [[nodiscard]]
    auto Nominal(const std::string& name, bool enumeration) const -> bool
    {
        bool hitCycle = false;
        return Nominal(name, enumeration, hitCycle);
    }

private:
    struct ActiveGuard
    {
        std::unordered_set<std::string_view>& m_Active;
        std::string_view m_Key;
        ActiveGuard(std::unordered_set<std::string_view>& active, std::string_view key) : m_Active(active), m_Key(key)
        {
            m_Active.insert(m_Key);
        }
        ~ActiveGuard()
        {
            m_Active.erase(m_Key);
        }
        ActiveGuard(const ActiveGuard&) = delete;
        auto operator=(const ActiveGuard&) -> ActiveGuard& = delete;
    };

    [[nodiscard]]
    auto Nominal(const std::string& name, bool enumeration, bool& hitCycle) const -> bool
    {
        if (m_Program.m_TraitsFinal)
        {
            const auto& memo = *m_Program.m_NominalContainsArray;
            if (const auto k_Hit = memo.find(name); k_Hit != memo.end())
            {
                return k_Hit->second;
            }
        }
        if (m_Active.contains(name))
        {
            hitCycle = true;
            return false;
        }

        bool foundArray = false;
        bool localCycle = false;
        if (enumeration)
        {
            const auto k_Found = m_Program.m_Enumerations->find(name);
            if (k_Found == m_Program.m_Enumerations->end() || !k_Found->second->m_Generics.empty())
            {
                return false;
            }
            const ActiveGuard k_Guard(m_Active, k_Found->first);
            for (const auto& variant : k_Found->second->m_Variants)
            {
                for (const auto& field : variant.m_Fields)
                {
                    foundArray = foundArray || Contains(field.m_Type, localCycle);
                }
            }
        }
        else if (const auto k_Found = m_Program.m_Structures->find(name); k_Found != m_Program.m_Structures->end())
        {
            // Packed layouts, bitfields and C unions have byte-storage bodies with
            // no typed leaves. The ABI passes them indirectly just like arrays.
            const auto& record = *k_Found->second;
            if (!record.m_Generics.empty())
            {
                return false;
            }
            const ActiveGuard k_Guard(m_Active, k_Found->first);
            foundArray =
                Layout::PackedCap(record.m_Annotations) != 0 || record.m_CUnion || Layout::HasBitfields(record);
            for (const auto& field : record.m_Fields)
            {
                foundArray = foundArray || Contains(field.m_Type, localCycle);
            }
        }
        else
        {
            return false;
        }

        if (localCycle && !foundArray)
        {
            hitCycle = true;
        }
        else if (m_Fill)
        {
            m_Fill->emplace(name, foundArray);
        }
        return foundArray;
    }

    const Program& m_Program;
    StringUnorderedMap<bool>* m_Fill;
    mutable std::unordered_set<std::string_view> m_Active;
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
        (void)k_Passing.Nominal(entry.first, true);
    }
    for (const auto& entry : *program.m_Structures)
    {
        (void)k_Passing.Nominal(entry.first, false);
    }
}

auto ContainsArray(const Program& program, const Type& type) -> bool
{
    bool hitCycle = false;
    return ArrayPassing(program, nullptr).Contains(type, hitCycle);
}
} // namespace Agni
