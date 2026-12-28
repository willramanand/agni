#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include "cache/snapshot/References.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"

namespace Agni::SnapshotInternal
{

auto NormalizeDisplayDots(std::string_view tv) -> std::string;

// NOLINTNEXTLINE(bugprone-exception-escape): unordered_set move allocates on
// MSVC
struct PtrLookup
{
    std::unordered_set<std::string> m_StdModules;
    std::unordered_set<std::string> m_ExternalModules;
    std::unordered_map<const Unit*, std::string> m_UnitToMod;
    std::unordered_map<const Module*, std::string> m_ModToName;
    std::unordered_map<const Interface*, SnapIfaceRef> m_IfaceToRef;
    std::unordered_map<const Function*, SnapFnRef> m_FnToRef;
    std::unordered_map<const Structure*, SnapStructRef> m_StructToRef;
    std::unordered_map<const Enumeration*, SnapEnumRef> m_EnumToRef;
    std::unordered_map<const Constant*, SnapConstRef> m_ConstToRef;
    std::unordered_map<std::string, std::string> m_NominalToMod;
    // Closure env templates of owned closures -> the closure's module. They live
    // in `program.closure_environments` (no `module.structures` index), so a
    // generic closure's env instance names its `instance_of` by type name
    // (`SnapStructRef::env_name`).
    std::unordered_map<const Structure*, std::string> m_ClosureEnvToMod;

    [[nodiscard]]
    auto KnowsModule(std::string_view mod) const -> bool
    {
        return m_StdModules.contains(std::string(mod)) || m_ExternalModules.contains(std::string(mod));
    }

    static auto BuildFiltered(const Program& program, const std::unordered_set<size_t>& ownedIndices,
                              bool allowExternal,
                              const std::unordered_set<std::string>* allowedExternalPackages = nullptr) -> PtrLookup;

    static auto Build(const Program& program) -> PtrLookup;
};

} // namespace Agni::SnapshotInternal
