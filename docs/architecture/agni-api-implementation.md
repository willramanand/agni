# API implementation record

> Status — proposed. Reviewed at `bada95fbd`.

> **Current toolchain** — The single `agni` executable supersedes the two-tool recommendation
> recorded below. See [installed files](agni-naming-sweep.md#installed-files) and
> [build identity](build-identity.md#what-must-hold) for current instructions.

The current pass starts at Agni `bada95fbd` and packages `6310b2a9`. See the [execution order](agni-api-cleanup-roadmap.md), the [original review](agni-api-cleanup-review.md) and the [migration notes](../migration/language.md). The table separates local edits from experiments. No new syntax or CLI mode ships in this change. Application migration remains deferred.

## D1 · Language and API decisions

| Item | Disposition | Evidence and remaining work |
| --- | --- | --- |
| 01 · API-01 | Keep typed receivers in source. | The isolated shorthand compiler preserved all 64 accepted and 18 rejected comparisons. A whitespace edit before a generic declaration still changes its public fingerprint. The editor grammar also rejects shorthand. Retain explicit `self.field`, specialized owners, pinned and owned forms. Resolve both gates before rollout. |
| 02 · API-08a | Keep explicit field names and initializers. | Twenty positive and ten negative pairs agreed. Both names support independent rename. The editor accepts a nested annotation abbreviation the compiler rejects. Require the same grammar in both before enabling it. |
| 03 · API-08b | Keep `field: move field`. | The separate move trial passed 19 positive and 11 negative pairs and 32 cancellation controls including intentional failures. The annotation discrepancy remains. The editor also rejects existing `consume self` statements. |
| 04 · API-09 | Group short runs with a shared parent. | Five reviewed groups in collections, Warp and Cord preserve 104 ordered import leaves across three files. The [index tests](../../tests/integration/test_docs_and_tooling.py) cover aliases, nested groups, comments and rejected input. Avoid editing a leaf if its comments cannot be preserved. |
| 05 · API-10 | Retain all 35 reviewed owner bounds. | Seven removals admitted additional linear calls. The other 28 failed to compile even with ordinary values. A shorter declaration must preserve the set of legal calls. |
| 06 · API-11 | Use 28 local contextual returns. | The named and inferred forms resolve to the same owner across 30 sites on three targets. Retain names in the nested TCP closure and the long TDS initializer. |
| 07 · API-12 | Remove seven redundant moves reported by W0939. | Four returns in [Any](../../stdlib/std/any.agni) and one Rhift sample preserve observed values and drops. The Veyl renderer and swapchain return `ok(recorded)` and `ok(fg_exec)`. All 169 Veyl tests passed on Windows. Retain explicit ownership in calls, field access and active loans. |
| 08 · API-13 | Keep explicit optional guards. Reject `?? return` and defer the two loop exits and diverging let-else. | The borrowed guard controls compile. The tested borrowed adapter results failed E0213. Reopen when two current consumers demonstrate a recurring need and the proposed binding preserves one evaluation and diverges on failure. |
| 09 · API-14 | Keep `return ok();` in fallible void functions. Defer bare return and reject fallthrough. | `return ok();` distinguishes success from missing returns. A future trial must distinguish aliases, nested results and generic closures, including cancellation. |
| 10 · API-15a | Reject grouped parameters. | Preserve the diagnostic for an omitted type. The prior review found no general readability case outside graphics that justified new grammar. |
| 11 · API-15b | Defer grouped fields independently. | Require per-field navigation, attributes, visibility, diagnostics and unchanged layout for a vector and a mixed-visibility record before revisiting. |
| 12 · API-16 | Keep contextual `fn` closures. | Concrete Seam callbacks preserve subscription events, allocation and drop order. The previous compiler rejected explicit owner parameters in two generic closure signatures with E0100. Both forms pass the isolated compiler comparison after the scope correction below. Keep the inferred Seam forms. |
| 13 · API-17 | Keep explicit imports. | The small grouped-import pilot reduced repeated parents. Reopen an explicit facade only if remaining costs warrant measuring its dependency graph, collisions, snapshot size and incremental effects. No automatic imports. |
| 14 · API-18 | Propagate identical errors directly at 13 sites. | The Weft comparisons preserve 20 request outcomes in each of four runs. SQL Wire retained the cleanup order and passed all 12 isolated checks per version. Preserve explicit remapping, recovery, deferred work and retry logic. |
| 15 · API-02–07 | Use existing whole-file helpers, distinct stream policies and explicit ownership transfer. | The five read sites now use `read_file` with separate `read_bytes` coverage. The Weft loops differ from generic helpers on interruptions and malformed read counts. Seam transfers its completed scope, saving one allocation and release per completion. See SQL and compatibility below. |

## SQL and compatibility

The direct SQLite study found twelve typed methods after the cardinality change, including the two new optional row methods. The experimental `params` spelling accepted empty, prebuilt and mixed borrowed arguments. The existing explicit slice and both trial paths recorded no Agni allocator requests in 1,000 prepared reads. The optimized trial executable grew by 2,560 bytes. Keep the explicit slice while evaluating the public contract, retry equivalence and quiet throughput. Preserve the executor interface.

Use `query_opt` when absence is expected and `query_one` when it must fail. An existing row with nullable fields is still present. Both reject a second row. Use `transaction_typed` for business errors that must roll back the callback. Handle begin, callback and commit failures separately. A lost commit acknowledgement requires reconciliation before replay. Emit success effects only after a known commit.

The six checked library manifests identify version 0.2.0 and do not specify a compiler floor. A matched local graph passing offline checks establishes compatibility with that build only. Before publishing breaking contracts, identify a compatible compiler revision, version the affected packages and refresh affected edges and locks together. To roll back, restore dependent code, fixtures and locks with their old library declarations, then restore the matching compiler. Do not reuse package snapshots across incompatible versions.

### CSV export and publication

A local SQLite trial compared cursor and eager export with identical CSV bytes and digest.
For 20,000 rows, median peak process working set was 5,996,544 versus 17,575,936 bytes
for the report and 6,258,688 versus 18,038,784 bytes for the records file. Three runs
per case include runtime and driver memory. An ordered query can still buffer rows in
the driver. Release the cursor before updating completion metadata and release the
connection before serving the file.

Finish and synchronize the temporary file before publication. Preserve an existing
identical file on retry. After a confirmed rollback, compensate only for files newly
created by that attempt. An ambiguous commit needs reconciliation. Concurrent trials
used distinct paths and databases. Writers sharing one destination need coordination
or a no-replace operation. File synchronization alone cannot guarantee that a renamed
directory entry survives a crash.

## D2 · Command routing

Prefer the existing compiler integration path while evaluating one documented command for standalone and project use. The Windows trial compared the existing pair, a delegating command and a modular combined link. All 85 applicable checks passed, including argument conflicts, exit codes, JSON, stdio initialization, locked projects and isolated daemons reporting the same build ID.

The combined executable occupied 25,033,216 bytes against 40,308,736 bytes for the existing pair. The delegating pair used 40,313,856 bytes. These totals exclude the standard library, vendor artifacts and legacy aliases. LLDB stopped at both requested lines in each of the variable and atomic fixtures on Windows for all three layouts. Each layout also passed four language server tests covering overlays, aliases, watched sources and a local path dependency. The language server left a missing project lockfile absent. Offline fetch restored it, then locked check, build and run left its hash unchanged. All three programs returned 84. Process startup, interruption and cross-platform measurements remain open.

In a separate relocation check all three layouts resolved standard modules through the original source checkout. All twelve inspected metadata records pointed there. Removing the staged standard library left those runs working. The release workflow builds both tools on Windows and Linux. The package validator requires a separate `agnic`. Keep both tools and resolve installed standard library discovery before claiming a standalone installation. Retest on a clean host with the checkout absent and verify a clear failure for missing library files. The trials made no changes to installed tools.

## Compiler regressions

A package snapshot now tracks transitively imported standard-library sources and bypassed local re-exports. A change before a generic declaration can change its source-position identity. An equal-length redirect of a re-export can select a different declaration even when the original and new targets remain in the package. Rebuild affected packages on either edit and reuse unchanged ones. Skip publishing a downstream snapshot if a required upstream surface is unavailable.

The borrow checker keeps stable type identities for obligations restored through returned mutable references. Replacing a flow state in a loop must preserve the type associated with each binding. The [loop fixture](../../tests/fixtures/mutable_return_loop.agni) covers a linear generic batch, a split borrow and a successful consume. The companion compiler test also verifies E0208 for an omitted consume.

A closure inside a generic method can name parameters of the enclosing type. Previously,
explicit parameter annotations could produce E0100, and combining a contextual parameter
with a method parameter could leave an unresolved type at code generation. The parser
keeps the enclosing type names in scope. The checker follows literal references to reuse
the owner's and method's declared parameters, preserving their order, constraints and
identity. A failed bound is diagnosed once. A separate signature error still allows
diagnostics for the closure's own types. The [generic closure fixture](../../tests/fixtures/generic_owner_closure.agni)
covers a forward declaration, two instantiations, nested equality callbacks, a constant
and a linear type parameter. The direct generic async call that independently fails
with E0414 remains outside this correction.

## Verification and performance follow-up

The compiler and packages were checked together on Windows x64 and Ubuntu x86-64. The Linux counter gate uses the upstream LLVM toolchain in [Linux CI](../../scripts/ci-linux.sh). Its [reference](../../benchmarks/perf-gate/expected.json) was measured on unmodified Agni `47315adec` with upstream LLVM 23.1.6. The candidate matched the reference and rejected a one-byte change to the expected cold link input. Distribution LLVM builds can embed different runtime archives. On Ubuntu LLVM 23.1.8, an independent rebuild of the same original revision and the candidate matched each other across all four scenarios. Compare builds with the same toolchain and keep the CI reference intact.

The following Windows release measurements use the median change within matched pairs. They are component measurements. They do not predict end-to-end application throughput.

| Area | Decision | Observed cost and trade-off |
| --- | --- | --- |
| S1 | Validate well-formed text once. For malformed text, size the remaining replacements before changing the string. | Against the corrected reader, byte, aligned and split reads fell 36.5%, 15.7% and 29.8%. Allocation counts matched in all five cases. |
| S2 | Check duplicate policy without changing key order or the winning value. | The optimized implementation reduced time by 48–57% for the explicit `keep_first` and `keep_last` workloads relative to the first corrected version. |
| C1, C2, C4 | Validate spellings before parsing. Borrow local argument definitions when no inherited arguments must be merged. | Parsing took 28% less time with four options and 46% less with 32 than the original. The 32-option case used 60 allocation requests per parse, down from 134. |
| S4 | Check both ends of an ordered-map node before searching the interior. Preserve the previous value on replacement. | Two studies with ten pairs each reduced ascending workload time 23–26% and shuffled time 7–9%. Reverse order fell 3–5%, with one interval including zero. These workloads include reads and replacement. |
| W1 | Borrow a single request value when calling `parse_many`. Collect all matching values when there are several. | With one query and one header, allocation requests fell from eight to four. Optional binding fell 37% from the first corrected version but still took 17% longer than required binding. Scalar and two-value intervals included zero. |
| W3 | Scan delimiters in borrowed text while preserving quoted parameters. | Against the corrected version, parsing fell 31.8%, selection 21.9% and list processing 23.8% over 16 pairs each. |
| Q1 | Check for a conflicting column owner when resolving a renamed field. Select the same witness in either declaration order. | On a 32-field record, last-field resolution fell from 3.02 to 2.59 ns. A renamed field took 3.88 ns versus 2.47 ns with the original first-match behavior. That original behavior could select the wrong column. |
| Q6 | Transfer parameters during execution. Retain independent copies for borrowed inspection. | An early SQLite measurement with many strings rose 17.8%. In a fresh matched build the assembly path fell 49% and the SQLite query fell 9.9%. Toolchain, dependencies and code layout differed between studies. The cause of the discrepancy remains uncertain. |
| V6 | Borrow for reads and explicitly request a copy for ownership. | An earlier mixed workload made the owned copy look slower. Fresh processes copying 10,000 rows with 16 other fields gave a paired median change of +0.01% over eight pairs. The interval ran from −1.05% to +4.10%. At 1,000 rows a matched installation gave 1.0–1.1% increases, while changing setup alone in the same binary changed copy time by 24%. Setup matters, although it does not fully explain the earlier 127% increase without unrelated fields. These measurements use the earlier Veyl benchmark snapshot. |
| FP08 | Use the authorized team ID directly for a single parent. Join to the authorized scope for larger sets. | At 50 teams the query count fell from 101 to 3 and elapsed time fell 79%. The intervals for zero and one team included zero. |

### Rollback order

Revert dependent examples, consumers and lockfile changes with the contract they use. Restore the package revision before rolling back standard-library APIs or compiler fixes that those packages require. Rebuild both tools and regenerate the standard index when changing the standard library. If a performance change needs to be isolated, retain the regression test and the corrected behavior. Reverting deterministic column selection or atomic publication alone can restore incorrect results. Keep the Linux CI step and its toolchain-specific reference together.

### Reproducing the checks

Run `python -I scripts/gen_std_index.py --check` from the compiler checkout. Use the Release CLI with the compiler, standard library and staged vendor archives from the same build. Point `AGNI_PACKAGES_DIR` at the corresponding packages directory. In each affected package, run `agni check --offline --locked`, `agni check --lint --offline --locked` and `agni test --offline --locked`. Repeat tests with `--release` in Cord, Warp, Spool and Weft. Use `ctest --test-dir <build> -R '^perf-gate$' --no-tests=error --output-on-failure` with the pinned upstream toolchain for the compiler counters. The Windows-only Veyl GPU benchmark requires a Windows runner. ProjectThoth integration remains deferred.
