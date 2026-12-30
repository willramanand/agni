#pragma once

// Whole-program reachability before code generation.
//
// agni check verifies generic definitions parametrically. agni build expands
// generic bodies, const for loops and generic destructors on demand from live
// roots, including retained functions in summary-eligible units. Unreachable
// invalid instantiations remain harmless. Reachable ones still fail the build.

#include <cstddef>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "base/Digest.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "partition/DemandGraph.hpp"
#include "source/Span.hpp"

namespace Agni
{
struct Partition;

struct ReachabilityOptions
{
    bool m_IsExec = true;
    bool m_Library = false;
    bool m_TestBuild = false;
    bool m_BenchBuild = false;
    bool m_WholeProgram = false;
    std::string m_FuzzTarget;
    // Optional substring filter (`--test-filter`) applied to root-package unit tests.
    std::string m_TestFilter;
    // When true at O1 (`--dev-shared-deps`), copy explicit `@codegen::inline` and
    // small generic instances across CGUs so they stay inlinable across DLL borders.
    bool m_ExplicitInlineCrossUnit = false;
    // Safe default: callers (e.g. `main.cpp` build/run, NOT `--emit-obj` or panic
    // gate) explicitly opt in (`disabled = false`).
    bool m_Disabled = true;
    // Build debug info level ("none" permits guarded body-sharing analysis).
    std::string m_DebugLevel = "full";
};

// Direct outgoing reachability edges of one checked plain function, persisted
// in `summaries.reach` so a later build that skips lexing/parsing this body via
// module summaries still computes the exact same reachability closure.
struct SummaryFunctionReach
{
    std::string m_LinkName;
    std::vector<std::string> m_Callees;
    std::vector<std::string> m_NominalTypes;
};

// NOLINTNEXTLINE(bugprone-exception-escape): MSVC move may allocate
struct SummaryReachMap
{
    // Keyed by raw predict digest bytes -> function link_name ->
    // SummaryFunctionReach.
    std::unordered_map<std::string, std::unordered_map<std::string, SummaryFunctionReach>> m_Units;
};

// Non-owning view of a single build's skipped bodies. The summary records live
// in the caller throughout reachability and placement. No cache I/O during
// either pass.
struct ReachabilityReplay
{
    using Call = std::shared_ptr<const InstanceCall>;
    using Calls = std::vector<Call>;
    const SummaryReachMap* m_Edges = nullptr;
    std::span<const Digest> m_Predictions;
    const std::unordered_map<const Function*, Calls>* m_ByFunction = nullptr;
    std::span<const Calls> m_ByUnit;

    [[nodiscard]]
    auto Outgoing(size_t unit, const Function& fn) const -> const SummaryFunctionReach*;
    [[nodiscard]]
    auto FunctionCalls(const Function& fn) const -> std::span<const Call>;
};

// NOLINTNEXTLINE(bugprone-exception-escape): MSVC move may allocate
struct Reachability
{
    bool m_Pruned = false;
    std::unordered_set<const Function*> m_ReachableFunctions;
    std::unordered_set<const Function*> m_ReachableExternFunctions;
    std::unordered_set<const GlobalDeclaration*> m_ReachableStatics;
    std::unordered_set<const GlobalDeclaration*> m_ReachableExternGlobals;
    std::unordered_set<std::string> m_ReachableGenericDestructors;
    std::unordered_map<const Function*, const Function*> m_ExpandedNonGeneric;
    std::optional<DemandGraph> m_DemandGraph;
};

struct ReachabilityExpander
{
    std::function<const Function*(const Function&, size_t unit)> m_ExpandConcrete;
    std::function<void(const std::shared_ptr<const InstanceCall>&, Span, size_t unit)> m_Instantiate;
};

auto ReachabilityEnabled(const ReachabilityOptions& opts) -> bool;

auto TypeMentionsAnyParameter(const Type& t) -> bool;

// Single O(nodes) pass collecting concrete nominal type names
// (`std::string_view` referencing `TypeName::str()`, no copy) from subtrees
// that contain no type parameters.
void CollectConcreteNominals(const Type& t, const std::function<void(std::string_view)>& onName);

// Shared AST walk visiting every reachable expression and embedded type
// annotation (including match patterns, guard expressions, drop paths, and
// `const for` metadata).
void WalkReachStmt(const Stmt& s, const std::function<void(const Expr&)>& onExpr,
                   const std::function<void(const Type&)>& onType);

struct ReachabilityError
{
    enum class Kind
    {
        SummaryStale,
        InternalError
    };
    Kind m_Kind = Kind::InternalError;
    std::string m_Message;
};

// Computes the conservative whole-program reachability closure over `program`,
// driving demand-driven `const for` expansion and generic monomorphization
// through `expander`.
[[nodiscard]]
auto ComputeReachability(const Program& program, Partition& partition, const ReachabilityOptions& opts,
                         const ReachabilityExpander& expander, const ReachabilityReplay& replay)
    -> std::expected<Reachability, ReachabilityError>;

// Extracts direct outgoing reachability targets from a checked function (used
// for `summaries.reach`).
auto ExtractFunctionReach(const Program& program, const Function& f) -> SummaryFunctionReach;
} // namespace Agni
