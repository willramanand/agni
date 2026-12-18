# Reachability-Driven Native & Vendored Link Demand (`L5.1b`)

> Status — implemented. Reviewed at `b96b6dff7`.

## Why this replaces the module tables

Previously, `src/modules.cpp` carried two compiled-in tables (`module_system_links` and
`module_vendor_links`), and `src/main.cpp` collected every loaded unit's entries by iterating over
all `program.units` unconditionally. Any facade import such as `import std::sql::Uuid` (which pulls
`std::sql` and its re-export children into `program.units` prior to `L5.2`) forced linker demand
for `sqlite`, `aws-lc`, `argon2`, and platform system libraries even when the program only called
`Uuid.nil()`.

`L5.1b` deletes both hardcoded module tables and derives native link demand exclusively from the
set of `extern C` declarations reached by whole-program reachability, annotated directly in `.agni`
source with `@link::library(...)`.

## Annotation and validation (`src/annotations.cpp`, `src/modules.cpp`)

- `@link::library("<name>"[, ...])` (`Argument::FeatureList`) is registered in `src/annotations.cpp`
  on targets `CFunction | Static`.
- `validate_declared_link_libraries` runs after type/borrow checking (before `check`, `doc`,
  snapshot publishing, and `build`):
  - Only bodiless `extern C fn` (`Function::CAbi::Extern`) and `extern C let / var`
    (`GlobalDeclaration::c_extern`) declarations may carry `@link::library`; Agni-defined
    functions/globals (including bodied `extern C fn` callbacks) are rejected with `E0801`.
  - `valid_declared_link_library` enforces bounded library identifiers (`1..128` ASCII
    alphanumeric, `_`, `-`, or `.` characters; no leading `-` or `.`, no trailing `.`, and no
    `..`), rejecting linker flag injection (`-l...`, `--...`), paths, and traversal tokens with
    `E0801`.
  - Per-attribute, per-module, and whole-program distinct library counts are bounded by
    `max_link_libraries` (`256`). Multiple `extern C` declarations within a module sharing the
    same library name (e.g. `stdlib/std/sys/vendor/awslc.agni`) count once toward the distinct limit.

## Reachability and demand collection (`src/codegen/reachability.cpp`, `src/codegen/cgu.cpp`, `src/main.cpp`)

- `compute_reachability` records reached `Function::CAbi::Extern` declarations into
  `Reachability::reachable_extern_functions` and reached `GlobalDeclaration::c_extern` globals into
  `Reachability::reachable_extern_globals` across both AST traversal and `summaries.reach`
  hydration, preferring the calling unit's own extern declaration when multiple modules declare the
  same C symbol.
- `mark_unit_live_if_summary_eligible` continues to stabilize non-extern definitions in live
  summary-eligible units while skipping `Function::CAbi::Extern` declarations so unused externs in
  the same module never generate spurious link demand.
- `partition` copies reached externs `(unit_index, decl)` onto `Partition` (falling back to all
  extern declarations only when reachability pruning is disabled).
- `collect_program_link_demands` inspects `Partition::reached_extern_functions` and
  `Partition::reached_extern_globals`:
  - Shipped `std::sys::vendor::*` declarations or libraries with an installed `<vendor_root>/<lib>/DEPS`
    manifest feed `vendor_needed` (`vendor_link_inputs` + `<output>.THIRD_PARTY_NOTICES.txt`), plus
    `AGNI_INTERNAL_VENDOR_LINKS` test fixture overrides when set.
  - All other `@link::library` names feed `system_links` (`link_library_argument`), joined by any OS
    system libraries (`vendor_archive_system_links`) required by the linked `vendored.libs` closure
    on the selected target OS.
- `scripts/gen_vendor_bindings.py`, `stdlib/std/sys/vendor/*.agni`, `stdlib/std/net/{tcp,udp,wait,tls}.agni`,
  `stdlib/std/crypto/x509/system_roots.agni`, `stdlib/std/context/wake.agni`, `stdlib/std/task/poll.agni`,
  and `stdlib/std/os/windows/{ole,bstr,eventlog,service}.agni` declare their native libraries directly
  on their `extern C` declarations.
