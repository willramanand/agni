// Systems hover blocks (R3d.4, D262). Read-only over the checked program:
// layouts come from the checker's nominal_layouts memo, so offsets here are the
// ones lowering uses.
#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "analysis/ResolutionIndex.hpp"
#include "ir/TypeStorage.hpp"
#include "lsp/Documents.hpp"
#include "lsp/Systems.hpp"
#include "model/StorageLayout.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "sema/ReceiverView.hpp"
#include "source/Span.hpp"
#include "syntax/Selection.hpp"

namespace Agni::Lsp
{
namespace
{
auto WideText(Wide value) -> std::string
{
    const bool k_Negative = value < 0;
    auto magnitude = static_cast<unsigned __int128>(value);
    if (k_Negative)
    {
        magnitude = ~magnitude + 1;
    }
    std::string digits;
    do
    {
        digits.insert(digits.begin(), static_cast<char>('0' + static_cast<int>(magnitude % 10)));
        magnitude /= 10;
    } while (magnitude != 0);
    return k_Negative ? "-" + digits : digits;
}
auto HexText(Wide value) -> std::string
{
    auto magnitude = static_cast<unsigned __int128>(value);
    std::string digits;
    do
    {
        digits.insert(digits.begin(), "0123456789abcdef"[static_cast<int>(magnitude % 16)]);
        magnitude /= 16;
    } while (magnitude != 0);
    return "0x" + digits;
}
auto FloatingText(double value) -> std::string
{
    std::array<char, 40> buffer{};
    const auto k_Done = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
    return {buffer.data(), k_Done.ptr};
}
auto UnitAt(const Program& program, const std::string& path) -> const Unit*
{
    for (const auto& unit : program.m_Units)
    {
        if (unit->m_Source && unit->m_Source->m_Path == path)
        {
            return unit.get();
        }
    }
    return nullptr;
}
auto Holds(Span outer, Span inner) -> bool
{
    return outer.m_Start <= inner.m_Start && inner.m_End <= outer.m_End;
}
auto Plural(uint64_t bytes) -> std::string
{
    return std::to_string(bytes) + (bytes == 1 ? " byte" : " bytes");
}
// The checker's nominal layout of `module.name`, when it has one inside the
// storage limit.
auto Nominal(const Program& program, const std::string& module, const std::string& name) -> std::optional<StorageLayout>
{
    if (!program.m_NominalLayouts)
    {
        return std::nullopt;
    }
    const auto k_Found = program.m_NominalLayouts->find(module + "." + name);
    if (k_Found == program.m_NominalLayouts->end() || k_Found->second.m_Size > k_StorageLimit)
    {
        return std::nullopt;
    }
    return k_Found->second;
}
auto Conditions(const std::vector<TargetPredicate>& list, const std::string& target) -> std::string
{
    if (list.empty())
    {
        return {};
    }
    std::string text;
    for (const auto& condition : list)
    {
        text += std::string(text.empty() ? "`" : " + `") + TargetAnnotationText(condition) + "`";
    }
    return text + ": active for target '" + target + "'";
}
auto StructureLayout(const Program& program, const Structure& structure, StorageLayout total, const std::string& target)
    -> std::string
{
    std::string out =
        "size " + std::to_string(total.m_Size) + ", align " + std::to_string(total.m_Align) + " (" + target + ")";
    uint64_t end = 0;
    for (const auto& field : structure.m_Fields)
    {
        bool missing = false;
        const StorageLayout k_Part = Layout::LayoutWith(field.m_Type,
                                                        [&](const Type& named) -> StorageLayout
                                                        {
                                                            if (!program.m_NominalLayouts)
                                                            {
                                                                missing = true;
                                                                return {};
                                                            }
                                                            const auto k_Found =
                                                                program.m_NominalLayouts->find(named.m_Name);
                                                            if (k_Found == program.m_NominalLayouts->end())
                                                            {
                                                                missing = true;
                                                                return {};
                                                            }
                                                            return k_Found->second;
                                                        });
        if (missing)
        {
            return out; // a field whose type has no layout (unchecked): totals only
        }
        const auto k_Align = std::max<uint64_t>(k_Part.m_Align, 1);
        const auto k_At = (end + k_Align - 1) / k_Align * k_Align;
        if (k_At > end)
        {
            out += "\n- " + Plural(k_At - end) + " padding at " + std::to_string(end);
        }
        out += "\n- `" + field.m_Name + "`: offset " + std::to_string(k_At) + ", size " +
               std::to_string(k_Part.m_Size) + ", align " + std::to_string(k_Align);
        end = k_At + k_Part.m_Size;
    }
    if (total.m_Size > end)
    {
        out += "\n- " + Plural(total.m_Size - end) + " padding at " + std::to_string(end);
    }
    return out;
}
} // namespace
auto SystemsBlock(const Analysis& analysis, const SymbolReference& found) -> std::string
{
    if (!analysis.m_Program || found.m_Target.empty())
    {
        return {};
    }
    const auto& program = *analysis.m_Program;
    const auto* unit = UnitAt(program, found.m_Target);
    if (!unit)
    {
        return {};
    }
    const auto& module = unit->m_Module;
    const auto& target = analysis.m_Target;
    std::string facts;
    std::string active;
    switch (found.m_Kind)
    {
    case SymbolReference::Kind::Structure:
        for (const auto& structure : module.m_Structures)
        {
            if (!Holds(structure.m_Span, found.m_Declaration))
            {
                continue;
            }
            active = Conditions(structure.m_TargetConditions, target);
            if (structure.m_Poisoned || structure.m_Placeholder)
            {
                break;
            }
            if (const auto k_Total = Nominal(program, structure.m_ModuleName, structure.m_Name))
            {
                facts = StructureLayout(program, structure, *k_Total, target);
            }
            break;
        }
        break;
    case SymbolReference::Kind::Enumeration:
        for (const auto& enumeration : module.m_Enumerations)
        {
            if (!Holds(enumeration.m_Span, found.m_Declaration))
            {
                continue;
            }
            active = Conditions(enumeration.m_TargetConditions, target);
            if (enumeration.m_Poisoned || enumeration.m_Placeholder)
            {
                break;
            }
            if (const auto k_Total = Nominal(program, enumeration.m_ModuleName, enumeration.m_Name))
            {
                facts = "size " + std::to_string(k_Total->m_Size) + ", align " + std::to_string(k_Total->m_Align) +
                        " (" + target + ")";
            }
            break;
        }
        break;
    case SymbolReference::Kind::Constant:
        for (const auto& constant : module.m_Constants)
        {
            if (!Holds(constant.m_Span, found.m_Declaration))
            {
                continue;
            }
            active = Conditions(constant.m_TargetConditions, target);
            if (constant.m_Poisoned || constant.m_Placeholder || !constant.m_Expr)
            {
                break;
            }
            const auto& value = *constant.m_Expr;
            if (value.m_Constant)
            {
                const auto k_Number = *value.m_Constant;
                if (value.m_Type.m_Name == "bool")
                { // the checked type: an alias of bool too
                    facts = std::string("value ") + (k_Number != 0 ? "true" : "false");
                }
                else if (value.m_Type.m_Name == "char" && k_Number >= 0 && k_Number <= 0x10ffff)
                {
                    // c-debt-batch1: a char constant shows its scalar like a char
                    // literal.
                    char scalar[16];
                    std::snprintf(scalar, sizeof scalar, "U+%04X", static_cast<unsigned>(k_Number));
                    facts = std::string("value ") + scalar + " (" + WideText(k_Number) + ")";
                }
                else
                {
                    facts = "value " + WideText(k_Number);
                    if (k_Number >= 10)
                    {
                        facts += " (" + HexText(k_Number) + ")";
                    }
                }
            }
            else if (value.m_FloatingConstant)
            {
                facts = "value " + FloatingText(*value.m_FloatingConstant);
            }
            break;
        }
        break;
    case SymbolReference::Kind::Function:
    case SymbolReference::Kind::Method:
        for (const auto& function : module.m_Functions)
        {
            if (Holds(function.m_Span, found.m_Declaration))
            {
                active = Conditions(function.m_TargetConditions, target);
                if (function.m_InferredReceiverView.m_Active)
                {
                    const std::string k_Formatted =
                        FormatReceiverView(program, function, function.m_InferredReceiverView);
                    if (!k_Formatted.empty())
                    {
                        facts = "receiver view: `" + k_Formatted + "`";
                    }
                }
                break;
            }
        }
        break;
    case SymbolReference::Kind::Alias:
        for (const auto& alias : module.m_Aliases)
        {
            if (Holds(alias.m_Span, found.m_Declaration))
            {
                active = Conditions(alias.m_TargetConditions, target);
                break;
            }
        }
        break;
    case SymbolReference::Kind::Local:
    case SymbolReference::Kind::Field:
    case SymbolReference::Kind::Variant:
    case SymbolReference::Kind::Module:
    default:
        break;
    }
    if (facts.empty())
    {
        return active;
    }
    return active.empty() ? facts : facts + "\n\n" + active;
}
auto NewAllocation(const Analysis& analysis, const SymbolReference& type, std::string_view spelled) -> std::string
{
    if (!analysis.m_Program || type.m_Target.empty() ||
        (type.m_Kind != SymbolReference::Kind::Structure && type.m_Kind != SymbolReference::Kind::Enumeration))
    {
        return {};
    }
    const auto& program = *analysis.m_Program;
    const auto* unit = UnitAt(program, type.m_Target);
    if (!unit)
    {
        return {};
    }
    const auto& module = unit->m_Module;
    const auto k_Allocation = [&](const std::string& moduleName, const std::string& name)
    {
        const auto k_Total = Nominal(program, moduleName, name);
        return k_Total ? "allocates own " + (spelled.empty() ? name : std::string(spelled)) + " (" +
                             Plural(k_Total->m_Size) + ")"
                       : std::string();
    };
    for (const auto& structure : module.m_Structures)
    {
        if (Holds(structure.m_Span, type.m_Declaration))
        {
            return k_Allocation(structure.m_ModuleName, structure.m_Name);
        }
    }
    for (const auto& enumeration : module.m_Enumerations)
    {
        if (Holds(enumeration.m_Span, type.m_Declaration))
        {
            return k_Allocation(enumeration.m_ModuleName, enumeration.m_Name);
        }
    }
    return {};
}
} // namespace Agni::Lsp
