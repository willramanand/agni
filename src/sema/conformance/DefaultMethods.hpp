#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "model/Type.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct Function;
struct GenericParam;
struct Interface;
struct Program;
struct Unit;

// The template and synthesized method belong to their modules. Keep only
// their identities and the resolved specialization inputs until body checks.
struct DefaultConformanceUse
{
    Unit* m_Unit = nullptr;
    Span m_Span;
    Type m_Target;
    const Interface* m_Interface = nullptr;
    std::string m_Method;
    Function* m_DefaultTemplate = nullptr;
    std::vector<Type> m_InterfaceArgs;
    Function* m_Synthesized = nullptr;
};

[[nodiscard]]
auto SynthesizeDefaultMethod(Program& program, std::vector<DefaultConformanceUse>& uses, Unit& unit,
                             const Interface& interface, const Function& r, const Type& target,
                             const std::string& targetSpelling, const std::string& linkName, Span conformanceSpan,
                             bool exposed, const std::vector<GenericParam>* ownerGenerics,
                             const std::vector<Type>& interfaceArgs, const std::map<std::string, Type>& associatedTypes,
                             std::optional<size_t> conformanceStatement = std::nullopt) -> Function*;

} // namespace Agni
