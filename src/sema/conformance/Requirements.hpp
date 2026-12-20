#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <utility>

#include "model/Type.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "sema/passes/Signatures.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct Program;
struct Unit;
struct Interface;
struct Function;
// NOLINTNEXTLINE(bugprone-exception-escape): std::map move allocates on MSVC
// (bad_alloc only)
struct RequirementBindings
{
    Unit* m_Owner;
    const Type* m_Self;
    std::map<std::string, Type> m_Types;
    const Interface* m_Interface;
    // The impl's resolved type argument per interface parameter.
    std::map<std::string, Type> m_Arguments = {};
};

[[nodiscard]]
auto MentionsRequirementSelf(const Interface& interface, const Type& t) -> bool;
class RequirementMatcher
{
public:
    explicit RequirementMatcher(Program& program) noexcept : m_Program(program)
    {
    }
    // The keys borrow types in interface declarations for this semantic run.
    [[nodiscard]]
    auto Parts() const noexcept -> const RequirementParts&
    {
        return m_Parts;
    }
    [[nodiscard]]
    auto ResolveNonThrowing(Unit& unit, const Interface& interface, const Type& t, Span span) -> SemaBailKind;
    void Resolve(Unit& unit, const Interface& interface, const Type& t, Span span);
    [[nodiscard]]
    auto Matches(const Function& r, const Function& f, const RequirementBindings& c) const -> bool;
    [[nodiscard]]
    auto MatchesNonThrowing(const Function& r, const Function& f, const RequirementBindings& c,
                            SemaBailKind& bail) const -> bool;

private:
    [[nodiscard]]
    auto MatchesType(const Type& want, const Type& got, const RequirementBindings& c, Span span,
                     SemaBailKind& bail) const -> bool;
    [[nodiscard]]
    auto MatchesInScope(const Function& r, const Function& f, const RequirementBindings& c,
                        SemaBailKind& bail) const -> bool;
    Program& m_Program;
    RequirementParts m_Parts;
    std::map<std::pair<const Interface*, const Type*>, uint64_t> m_Lengths;
};

} // namespace Agni
