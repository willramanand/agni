#ifndef AGNI_SRC_PARTITION_REACHABILITY_H_
#define AGNI_SRC_PARTITION_REACHABILITY_H_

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
#include "source/Span.hpp"

namespace Agni {
struct Partition;

struct ReachabilityOptions {
  bool is_exec = true;
  bool library = false;
  bool test_build = false;
  bool bench_build = false;
  bool whole_program = false;
  std::string fuzz_target;
  // Safe default: callers (e.g. `main.cpp` build/run, NOT `--emit-obj` or panic
  // gate) explicitly opt in (`disabled = false`).
  bool disabled = true;
};

// Direct outgoing reachability edges of one checked plain function, persisted
// in `summaries.reach` so a later build that skips lexing/parsing this body via
// module summaries still computes the exact same reachability closure.
struct SummaryFunctionReach {
  std::string link_name;
  std::vector<std::string> callees;
  std::vector<std::string> nominal_types;
};

// NOLINTNEXTLINE(bugprone-exception-escape): MSVC move may allocate
struct SummaryReachMap {
  // Keyed by raw predict digest bytes -> function link_name ->
  // SummaryFunctionReach.
  std::unordered_map<std::string,
                     std::unordered_map<std::string, SummaryFunctionReach>>
      units;
};

// Non-owning view of a single build's skipped bodies. The summary records live
// in the caller throughout reachability and placement. No cache I/O during
// either pass.
struct ReachabilityReplay {
  using Call = std::shared_ptr<const InstanceCall>;
  using Calls = std::vector<Call>;
  const SummaryReachMap* edges = nullptr;
  std::span<const Digest> predictions;
  const std::unordered_map<const Function*, Calls>* by_function = nullptr;
  std::span<const Calls> by_unit;

  const SummaryFunctionReach* Outgoing(size_t unit, const Function& fn) const;
  std::span<const Call> FunctionCalls(const Function& fn) const;
};

// NOLINTNEXTLINE(bugprone-exception-escape): MSVC move may allocate
struct Reachability {
  bool pruned = false;
  std::unordered_set<const Function*> reachable_functions;
  std::unordered_set<const Function*> reachable_extern_functions;
  std::unordered_set<const GlobalDeclaration*> reachable_statics;
  std::unordered_set<const GlobalDeclaration*> reachable_extern_globals;
  std::unordered_set<std::string> reachable_generic_destructors;
  std::unordered_map<const Function*, const Function*> expanded_non_generic;
};

struct ReachabilityExpander {
  std::function<const Function*(const Function&, size_t unit)> expand_concrete;
  std::function<void(const std::shared_ptr<const InstanceCall>&, Span,
                     size_t unit)>
      instantiate;
};

bool ReachabilityEnabled(const ReachabilityOptions& opts);

bool TypeMentionsAnyParameter(const Type& t);

// Single O(nodes) pass collecting concrete nominal type names
// (`std::string_view` referencing `TypeName::str()`, no copy) from subtrees
// that contain no type parameters.
void CollectConcreteNominals(
    const Type& t, const std::function<void(std::string_view)>& on_name);

// Shared AST walk visiting every reachable expression and embedded type
// annotation (including match patterns, guard expressions, drop paths, and
// `const for` metadata).
void WalkReachStmt(const Stmt& s,
                   const std::function<void(const Expr&)>& on_expr,
                   const std::function<void(const Type&)>& on_type);

struct ReachabilityError {
  enum class Kind { kSummaryStale, kInternalError };
  Kind kind = Kind::kInternalError;
  std::string message;
};

// Computes the conservative whole-program reachability closure over `program`,
// driving demand-driven `const for` expansion and generic monomorphization
// through `expander`.
[[nodiscard]] std::expected<Reachability, ReachabilityError>
ComputeReachability(const Program& program, Partition& partition,
                    const ReachabilityOptions& opts,
                    const ReachabilityExpander& expander,
                    const ReachabilityReplay& replay);

// Extracts direct outgoing reachability targets from a checked function (used
// for `summaries.reach`).
SummaryFunctionReach ExtractFunctionReach(const Program& program,
                                          const Function& f);
}  // namespace Agni

#endif  // AGNI_SRC_PARTITION_REACHABILITY_H_
