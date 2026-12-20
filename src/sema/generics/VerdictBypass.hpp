#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "model/BodyChecks.hpp"

namespace Agni
{

struct Enumeration;
struct Function;
struct Interface;
struct Module;
struct Program;
struct Structure;
struct Type;

using GenericCallEdges = std::unordered_map<const Function*, std::vector<ProgramGenericCallEdge>>;

// A check borrows the program's frozen declaration tables. Only an exact
// upstream prediction can justify reusing an earlier successful verdict.
class VerdictBypassContext
{
public:
    explicit VerdictBypassContext(Program& owner);
    [[nodiscard]]
    auto CachedPass(const Function& rootFunction, const std::vector<Type>& rootArgs,
                    const GenericCallEdges& edgesByFunction) const -> bool;

private:
    [[nodiscard]]
    auto UnitUnchanged(size_t unit) const -> bool;
    [[nodiscard]]
    auto NominalOwnerUnit(const Type& t, const Structure*& outStructure, const Enumeration*& outEnumeration) const
        -> size_t;
    [[nodiscard]]
    auto ImplUnitsUnchanged(std::string_view name) const -> bool;
    [[nodiscard]]
    auto TypeUnchanged(const Type& t, std::unordered_set<std::string>& visitedNominals) const -> bool;

    Program& m_Program;
    std::unordered_map<const Function*, size_t> m_FunctionUnits;
    std::unordered_map<std::string_view, size_t> m_NominalUnits;
    std::unordered_map<const Module*, size_t> m_ModuleUnits;
    std::unordered_map<const Interface*, size_t> m_InterfaceUnits;
    std::unordered_map<std::string, std::vector<size_t>> m_ImplementationUnits;
};

} // namespace Agni
