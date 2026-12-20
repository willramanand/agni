#ifndef AGNI_SRC_DRIVER_PANIC_GATE_H_
#define AGNI_SRC_DRIVER_PANIC_GATE_H_

// R6a-5 panic reachability gate. Only --deny-panic-from requests this
// analysis of exported C functions.

#include <expected>
#include <string>
#include <vector>

#include "model/SummaryStale.hpp"

namespace Agni {
struct Program;
struct Source;

struct PanicGateOptions {
  // The `export C fn` symbols to prove panic-free (in command-line order, no
  // duplicates).
  std::vector<std::string> entries;
  // `--panic-allowlist=FILE`: `name: reason` lines; empty = none.
  std::string allowlist_path;
  // The build's settings that change which checks lowering emits.
  bool release = false;
  bool unsafe_checks = false;
};

// Lowers the program to text IR (the build's own partition and checks), builds
// the call graph of every CGU and walks it from each entry. A reachable
// `crux_panic` (checked-op trap, bounds / unwrap failure, `panic`),
// `crux_allocate` (allocation failure, P0005) or call through a function
// pointer (assumed to panic) is an E0613 on the entry naming the shortest call
// chain; all entries are reported, then returns with diagnostics recorded.
// Allowlisted functions are not entered. A bad entry or allowlist is E0005.
[[nodiscard]] std::expected<void, SummaryStale> CheckPanicReachability(
    Program& program, Source& report, const PanicGateOptions& options);
}  // namespace Agni

#endif  // AGNI_SRC_DRIVER_PANIC_GATE_H_
