#include "driver/LayoutReport.hpp"

#include <cstddef>
#include <map>
#include <string>

#include "ir/DataLayout.hpp"
#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/TypeName.hpp"
#include "model/Unit.hpp"
#include "support/json_escape/JsonEscape.hpp"

namespace Agni
{

auto LayoutReport(const Program& program) -> std::string
{
    std::map<std::string, std::string> records;
    for (const auto& unit : program.m_Units)
    {
        const auto& module = unit->m_Module;
        if (module.m_Name == "std" || module.m_Name.starts_with("std::") || module.m_Name.starts_with("std."))
        {
            continue;
        }
        for (const auto& structure : module.m_Structures)
        {
            const std::string k_Key = structure.m_Type.m_Name.Str();
            if (!structure.m_Generics.empty() || structure.m_Poisoned || !program.m_NominalLayouts ||
                !program.m_NominalLayouts->contains(k_Key))
            {
                continue;
            }
            const auto k_Laid = RecordLayout(program, structure);
            const auto k_Whole = k_Laid.m_Whole;
            std::string fields;
            for (size_t i = 0; i < structure.m_Fields.size(); ++i)
            {
                const auto& field = structure.m_Fields[i];
                const auto& place = k_Laid.m_Fields[i];
                std::string bits;
                if (place.m_BitWidth != 0)
                {
                    bits = ",\"bit_offset\":" + std::to_string(place.m_BitOffset) +
                           ",\"bit_width\":" + std::to_string(place.m_BitWidth);
                }
                fields += std::string(fields.empty() ? "" : ",") +
                          "{\"name\":" + Agni::Support::JsonString(field.m_Name) +
                          ",\"offset\":" + std::to_string(place.m_Offset) + bits +
                          ",\"size\":" + std::to_string(place.m_Storage.m_Size) +
                          ",\"align\":" + std::to_string(place.m_Storage.m_Align) + "}";
            }
            const char* kind = structure.m_CUnion     ? "c union"
                               : structure.m_CLayout  ? "c struct"
                               : structure.m_Distinct ? "distinct"
                                                      : "struct";
            records[k_Key] = "{\"name\":" + Agni::Support::JsonString(k_Key) + ",\"kind\":\"" + kind +
                             "\",\"size\":" + std::to_string(k_Whole.m_Size) +
                             ",\"align\":" + std::to_string(k_Whole.m_Align) + ",\"fields\":[" + fields + "]}";
        }
    }
    std::string out = "{\"records\":[";
    bool first = true;
    for (const auto& [k_Name, k_Record] : records)
    {
        out += (first ? "" : ",") + k_Record;
        first = false;
    }
    return out + "]}\n";
}

} // namespace Agni
