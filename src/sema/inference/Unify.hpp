#pragma once

#include <cstddef>
#include <functional>
#include <string_view>
#include <utility>
#include <vector>

#include "model/Type.hpp"
#include "sema/generics/Bindings.hpp"

namespace Agni
{

struct EvidenceOrigin;
struct Expr;
struct Function;
struct InferenceEvidence;
struct InferenceLimits;
struct InferenceStats;
struct Program;

struct UnifyHooks
{
    const Program& m_Program;
    std::function<bool(const Type&, const Type&)> m_MatchDefaultSelf;
    std::function<Type(const Function&, const Type&, const Bindings&)> m_Substitute;
    std::function<bool()> m_Aborted;
};

[[nodiscard]]
auto LengthMentionsUnbound(const Function& f, const Expr& e, const Bindings& bound) -> bool;

[[nodiscard]]
auto MentionsUnbound(const Program& program, const Function& f, const Type& t, const Bindings& bound) -> bool;

// An instance's template and arguments (null for any other type).
[[nodiscard]]
auto InstanceParts(const Program& program, const Type& t) -> std::pair<const void*, const std::vector<Type>*>;

// Returns `T` when `t` is an instantiated `std::collection::array_list::ArrayList<T>`.
[[nodiscard]]
auto ArrayListElement(const Program& program, const Type& t) -> const Type*;

// Occurs check preventing infinite recursive substitution (§6.1).
// When `paramScope` is non-empty, only parameter leaves matching that scope count as occurrences.
[[nodiscard]]
auto OccursInType(const Program& program, const Function& f, size_t slotIndex, const Type& candidate,
                  const Bindings& bound, std::string_view paramScope = {}) -> bool;

// Binds unbound parameters mentioned in `pattern` from `actual`; false on shape clash,
// conflicting earlier binding, budget exhaustion, or abort.
// `&T` also matches `&mut X` (the call reborrows).
auto UnifyTypes(const UnifyHooks& hooks, const Function& f, const Type& pattern, const Type& actual, Bindings& bound,
                InferenceEvidence* evidence = nullptr, const EvidenceOrigin* origin = nullptr,
                InferenceStats* stats = nullptr, const InferenceLimits* limits = nullptr, bool occursCheck = false)
    -> bool;

} // namespace Agni
