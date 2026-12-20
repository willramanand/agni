#pragma once

#include <array>
#include <cstddef>
#include <functional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "arch_intrinsics.hpp"
#include "base/StringHash.hpp"

namespace Agni
{
struct Function;
struct Module;
struct Program;
struct Unit;

// A check borrows declarations from the program. Unit order, function vectors
// and conformance keys must stay stable for the lifetime of the corresponding
// tables. The checker can still resolve types and bodies through the pointers
// in a span, but cannot replace the entries or reorder the lookup results.
class DeclarationIndex
{
public:
    DeclarationIndex(const DeclarationIndex&) = delete;
    auto operator=(const DeclarationIndex&) -> DeclarationIndex& = delete;

    [[nodiscard]]
    auto UnitsNamed(std::string_view name) const -> std::span<Unit* const>;
    [[nodiscard]]
    auto UnitFor(const Module& module) const -> Unit*;
    // Synthesized methods have no slot in the source function vector.
    auto UnitFor(const Function* function) const -> const Unit*;
    static auto IsDeclaredFunction(const Module& module, const Function* function) noexcept -> bool;
    [[nodiscard]]
    auto ArchOwner(size_t slot) const -> const Module*
    {
        return m_ArchOwners[slot];
    }
    [[nodiscard]]
    auto FastMathOwner() const -> const Module*
    {
        return m_FastMathOwner;
    }

    // Filled after conformance registration. Lookup order is declarations
    // followed by synthesized methods, in source and synthesis order
    // respectively.
    [[nodiscard]]
    auto BodiesReady() const -> bool
    {
        return m_BodyIndexesReady;
    }
    auto FunctionsNamed(const Module* module, std::string_view name) const -> std::span<Function* const>;
    auto ImplementationsNamed(const Module* module, std::string_view name) const -> std::span<Function* const>;
    [[nodiscard]]
    auto HasConformanceMethod(std::string_view target, std::string_view method) const -> bool;

private:
    friend struct CheckIndex;
    explicit DeclarationIndex(const Program& program);
    void BuildBodyIndexes(const Program& program);

    struct PairSvHash
    {
        auto operator()(const std::pair<std::string_view, std::string_view>& p) const noexcept -> size_t
        {
            return std::hash<std::string_view>{}(p.first) ^
                   (std::hash<std::string_view>{}(p.second) * 0x9e3779b97f4a7c15ULL);
        }
    };
    // NOLINTNEXTLINE(bugprone-exception-escape): std::unordered_map move
    // allocates on MSVC
    struct ModuleFnIndex
    {
        StringUnorderedMap<std::vector<Function*>> m_ByName;
        StringUnorderedMap<std::vector<Function*>> m_ImplByMethod;
    };
    struct FnRange
    {
        const Function* m_Begin;
        const Function* m_End;
        const Unit* m_Unit;
    };
    StringUnorderedMap<std::vector<Unit*>> m_UnitsByName;
    std::array<const Module*, arch_modules.size()> m_ArchOwners{};
    const Module* m_FastMathOwner = nullptr;
    std::unordered_map<const Module*, Unit*> m_ModuleToUnit;
    std::vector<FnRange> m_FnRanges;
    std::unordered_map<const Module*, ModuleFnIndex> m_ModFns;
    std::unordered_set<std::pair<std::string_view, std::string_view>, PairSvHash> m_ConformanceTargetMethod;
    bool m_BodyIndexesReady = false;
};
} // namespace Agni
