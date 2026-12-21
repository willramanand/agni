#pragma once

#include <string>
#include <vector>

#include "model/Type.hpp"
#include "source/Span.hpp"

namespace Agni
{

class DeclarationRecovery;
class PhaseUnits;
struct Interface;
struct Program;
struct Unit;

struct ReachableInterface
{
    const Interface* m_Interface = nullptr;
    std::vector<Type> m_Args;
    Span m_OriginSpan = {};
    bool m_UnsafeRequired = false;
};

[[nodiscard]]
auto CanonicalInterfaceArgs(const std::vector<Type>& args) -> std::string;

[[nodiscard]]
auto FindInterfaceUnit(Program& program, const Interface& interface) -> Unit*;

[[nodiscard]]
auto FindInterfaceUnit(const Program& program, const Interface& interface) -> const Unit*;

// Resolve explicit parent interfaces for all interfaces, enforce visibility/privacy
// rules (C07), detect direct/indirect/expanding generic cycles (C05), and populate
// Interface::m_EffectiveSlots for non-generic interfaces with parents.
void ResolveInterfaceParents(Program& program, const PhaseUnits& units, DeclarationRecovery& recovery);

// Deterministic BFS closure of parent interfaces (excluding `root`), deduplicated by
// (const Interface*, CanonicalInterfaceArgs(args)). Diamonds yield one entry;
// distinct generic instantiations stay distinct.
[[nodiscard]]
auto CollectTransitiveParents(const Interface& root, const std::vector<Type>& rootArgs, Program& program,
                              const Type* selfType = nullptr) -> std::vector<ReachableInterface>;

} // namespace Agni
