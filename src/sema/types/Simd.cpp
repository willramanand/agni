#include "sema/types/Simd.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>

#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/TypeName.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/ImportedSymbols.hpp"
#include "sema/MemberLookup.hpp"
#include "sema/Substitution.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

// H7.3 (spec SIMD rule 1): `TxN` names `Simd<T, N>` when N * bits(T) is 64,
// 128, 256 or 512 and T is an integer, float or half lane type; nullopt for
// every other name.
auto SimdAlias(const std::string& name) -> std::optional<std::pair<std::string, uint64_t>>
{
    const auto k_X = name.find('x');
    if (k_X == std::string::npos || k_X < 2 || k_X + 1 >= name.size() || name.size() > 8)
    {
        return std::nullopt;
    }
    const std::string k_Lane = name.substr(0, k_X);
    uint64_t lanes = 0;
    for (size_t i = k_X + 1; i < name.size(); ++i)
    {
        if (name[i] < '0' || name[i] > '9' || (i == k_X + 1 && name[i] == '0'))
        {
            return std::nullopt;
        }
        lanes = lanes * 10 + static_cast<uint64_t>(name[i] - '0');
    }
    const Type k_T{TypeName(k_Lane)};
    if (!(k_T.Integer() || k_T.Floating()) || k_T.Character())
    {
        return std::nullopt;
    }
    const uint64_t k_Total = lanes * static_cast<uint64_t>(k_T.Bits());
    if (k_Total != 64 && k_Total != 128 && k_Total != 256 && k_Total != 512)
    {
        return std::nullopt;
    }
    return std::pair{k_Lane, lanes};
}
// The unqualified SIMD spellings are fallbacks. Look up an existing binding
// without resolving it, so a private or malformed type keeps its own
// diagnostic.
auto ShadowsSimd(const Program& program, const Unit& unit, const std::string& name) -> bool
{
    if (unit.m_BuiltinTypes.contains(name) || FindImportedSymbol(unit, name) || unit.m_Imports.contains(name) ||
        (unit.m_Module.m_AliasIndex && unit.m_Module.m_AliasIndex->contains(name)))
    {
        return true;
    }
    if (ActiveTypeParameters(program))
    {
        for (const auto& parameter : *ActiveTypeParameters(program))
        {
            if (parameter.m_Name == name && !parameter.m_ConstType)
            {
                return true;
            }
        }
    }
    const auto k_Key = unit.m_Module.m_Name + "." + name;
    return program.m_Structures->contains(k_Key) || program.m_Enumerations->contains(k_Key) ||
           std::any_of(unit.m_Module.m_Interfaces.begin(), unit.m_Module.m_Interfaces.end(),
                       [&](const auto& i)
                       {
                           return i.m_Name == name;
                       });
}
auto SimdTemplate(Program& program, Unit& unit, const std::string& name) -> bool
{
    if (name == "simd.Simd")
    {
        // A symbol-only import also makes its full path available, including
        // a re-export or an item imported under another name.
        return !FindModuleMember(program, unit, name) && !ShadowsSimd(program, unit, "simd");
    }
    return name == "std.simd.Simd" || (name == "Simd" && !ShadowsSimd(program, unit, name));
}
// `Simd<lane, lanes>` after the D-H7.1 checks (E0850).
auto SimdType(Source& source, const Type& lane, Wide lanes, Span span) -> Type
{
    if (lane.m_Form != Type::Form::Named || !(lane.Integer() || lane.Floating()) || lane.Character())
    {
        RecordThreadStop(source, "E0850",
                         "Simd lane type must be an integer, float, f16 or bf16 type, found " + DisplayType(lane),
                         span);
        return Type{};
    }
    if (lanes < 1 || lanes > 64)
    {
        RecordThreadStop(source, "E0850", "Simd lane count must be 1 to 64, found " + ConstArgumentText(lanes), span);
        return Type{};
    }
    return Type::SimdOf(lane, static_cast<uint64_t>(lanes));
}

} // namespace Agni
