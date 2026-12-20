#pragma once

#include <cstddef>
#include <span>
#include <vector>

#include "model/Arena.hpp"

namespace Agni
{

struct Program;
struct Unit;

enum class CheckScope
{
    Full,
    RootOnly,
    DependencySnapshot
};

// Unit membership and hydration are fixed before the first pass. Preserve
// source index order for declarations and dependency order for resolution.
// In a full check with no hydrated units, reuse the loader's dependency order.
class PhaseUnits
{
public:
    PhaseUnits(const Program& program, CheckScope scope);

    [[nodiscard]]
    auto RootOnly() const -> bool
    {
        return m_Scope == CheckScope::RootOnly;
    }
    [[nodiscard]]
    auto HasHydrated() const -> bool
    {
        return m_HasHydrated;
    }
    // The package entry will be a dependency in the consuming program.
    [[nodiscard]]
    auto RetainEntryChecks() const -> bool
    {
        return m_Scope == CheckScope::DependencySnapshot;
    }
    [[nodiscard]]
    auto DeclarationOrder() const -> std::span<const size_t>
    {
        return m_Declarations;
    }
    [[nodiscard]]
    auto DependencyOrder() const -> const std::vector<size_t>&;

private:
    const Program& m_Program;
    CheckScope m_Scope;
    bool m_HasHydrated = false;
    std::vector<size_t> m_Declarations;
    std::vector<size_t> m_Filtered;
};

// Restore both the active unit and the allocation arena on all exits.
// A body-only recheck uses the unit's declarations but the edited body's arena.
class ScopedUnitVisit
{
public:
    ScopedUnitVisit(Program& program, Unit* unit);
    ScopedUnitVisit(Program& program, const Unit* unit, AstArena* arena);
    ~ScopedUnitVisit();

    ScopedUnitVisit(const ScopedUnitVisit&) = delete;
    auto operator=(const ScopedUnitVisit&) -> ScopedUnitVisit& = delete;

private:
    Program& m_Program;
    const Unit* m_Outer;
    AstArenaScope m_ArenaScope;
};

} // namespace Agni
