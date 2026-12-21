#pragma once

// R6a-5 panic reachability gate. Only --deny-panic-from requests this
// analysis of exported C functions.

#include <expected>
#include <string>
#include <vector>

#include "model/SummaryStale.hpp"

namespace Agni
{
struct Program;
struct Source;

struct PanicGateOptions
{
    // The `export C fn` symbols to prove panic-free (in command-line order, no
    // duplicates).
    std::vector<std::string> m_Entries;
    // `--panic-allowlist=FILE`: `name: reason` lines; empty = none.
    std::string m_AllowlistPath;
    // The build's settings that change which checks lowering emits.
    bool m_Release = false;
    bool m_UnsafeChecks = false;
};

// Lowers the program to text IR (the build's own partition and checks), builds
// the call graph of every CGU and walks it from each entry. A reachable
// `crux_panic` (checked-op trap, bounds / unwrap failure, `panic`),
// `crux_allocate` (allocation failure, P0005) or call through a function
// pointer (assumed to panic) is an E0613 on the entry naming the shortest call
// chain; all entries are reported, then returns with diagnostics recorded.
// Allowlisted functions are not entered. A bad entry or allowlist is E0005.
[[nodiscard]]
auto CheckPanicReachability(Program& program, Source& report, const PanicGateOptions& options)
    -> std::expected<void, SummaryStale>;
} // namespace Agni
