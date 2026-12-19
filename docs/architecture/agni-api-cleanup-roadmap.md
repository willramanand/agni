# Agni API cleanup roadmap

> Status — proposed. Reviewed at `f3fd63286`.

The API work has a released baseline at Agni 0.6.0 and packages 0.3.0. The project policy follow-up is under review.

## First-party code quality

The [first-party style guide](../first-party-style.md) explains the conventions. Compare with Agni at `fead129b5` and packages at `b2d13536`. The compiler, standard library and package repositories have separate gates.

1. Publish conventions and check their examples with the compiler.
2. Inventory every authored module and every generated exclusion. Keep the findings with the CI run.
3. Implement checks on resolved code with negative cases and explicit severity controls.
4. Review public names, boolean arguments, closed choices, open wire values and resource lifetimes. Migrate consumers alongside breaking changes.
5. Split responsibilities and share repeated algorithms. Preserve intentional differences such as independent ownership and scheduling.
6. Document contracts, safety invariants, cleanup failures and allocation behavior at their owner. Count historical gaps separately from new ones.
7. Enforce the first-party profile without writing source. Fail CI when public documentation, safety justification or empty error handling regresses.
8. Verify diagnostics, compiled examples, generators, native tests, public surface and machine code. Keep timing evidence separate from deterministic checks.

## Project policy follow-up

See the [project policy guide](../manual/02-toolchain.md#project-policy) for the rule table and a two-member workspace. This extends API-12 and AS-04. Use a bounded, optional `agni-lint.toml` beside the manifest so that a severity change is independent of dependency resolution, lockfiles, target flags and native product identity. Keep the established `agni-fmt.toml` and formatter defaults.

1. Record the released compiler and package inventory, existing suppressions, platform targets, generated sources and lockfile exceptions.
2. Route the three high-confidence existing checks and two explicit restrictions through one rule catalog. Keep mandatory compiler diagnostics outside this policy. Test workspace locks, paths, scoped exceptions, safe edits and editor refresh.
3. Check lint and formatting without writes on strict project builds, including cache hits. Keep the default build, plain check and run free of optional lint analysis. Require a separate inventory check for tests, additional targets, generated artifacts and packages.
4. Apply the first-party profile, which inherits strict checks, consistently to the inventory. Regenerate derived sources from their actual generators. Preserve generation receipts and verify a second formatting and fix pass.
5. Compare semantic errors, cache work, output bytes, explicit lint cost, formatting and editor latency separately. Run timing comparisons only in an approved quiet window. Require a pinned candidate and green package checks before enabling the new CI gate for publication.

The compiler follow-up starts from Agni `51d4dab7` and packages `a294f0b8`. It adds [seventeen checked idioms](../manual/02-toolchain.md#idiom-checks) in four stages. The stages cover local expressions and guards, result and optional handling, iteration and allocation, and boolean call sites. Each rule has a positive case, a near miss and a compiling preferred form in `tests/test_lint_idioms.py`. The same suite exercises all five levels, exceptions, edit eligibility and precedence. The shared strict profile retains the idiom defaults. Team leads can promote individual rules after reviewing findings in their own corpus.

The standard library adopts strict checks in its development tree. `tests/test_std_policy.py` checks the source boundary and direct roots independently of consumers. Generated sources remain under their generators. Verify the rendered public index against both source snapshots when updating the formatter.

Keep repeated domain predicates, duplicate private helpers and drift between synchronous and asynchronous bodies for an explicit workspace review. Finding these requires comparing declarations across files and understanding deliberate differences in timing or recovery. Duplicate branch sequences and unnamed sentinels belong in human review until their effect and domain are known. Preserve W0928 for ignored typed errors. No ordinary check imposes nesting limits or bans cloning.

Defer whole-program recursion, unconditional recursion without reliable control-flow evidence, allocation heuristics, arbitrary scripts and plugins. A profile never changes overflow, panic, ownership, visibility, optimization, specialization or calling conventions.

Rollback starts by reverting policy adoption and its CI enforcement together. Keep intentional source fixes separate from generated output changes and restore generators together with their receipts. Revert compiler reporting and inspection last. Changing a profile alone does not require regenerating locks.

The implementation uses Agni `bada95fbd` and packages `6310b2a9` as its starting point. See [verification and performance](agni-api-implementation.md#verification-and-performance-follow-up) for measured outcomes, limitations and rollback order. See the [implementation record](agni-api-implementation.md) for the fifteen language and library decisions, compiler regressions and CLI experiments.

The decision tables retain the original evaluation at `47315adec`. The sequence below governs this pass.

This plan follows the [API and CLI review](agni-api-cleanup-review.md). It is independent of [RC stabilization](agni-simplification-roadmap.md). No syntax, command, API, migration or removal in this plan is approved for release. Freeze decisions that affect consumer source before 1.0. Implementation can move later where a compatible path exists.

## Implementation sequence

The implementation starts at Agni `bada95fbd` and packages `6310b2a9`. The [stabilization assessment](agni-simplification-review.md) keeps the pending release checks visible. This phase covers the language, compiler, standard library and first-party packages. ProjectThoth is deferred by request. T0–T3 remain recorded for later. Use package fixtures for shared behavior and keep application-specific acceptance open.

Use a single implementation per contract. For a justified source break, migrate callers and locks together. Do not add forwarding aliases. Reject an invalid Veyl batch in full and identify the first offending edit. A valid unchanged batch succeeds without publication. Existing command routing and grammar remain the baseline. Evaluate syntax experiments independently under the complexity gate. Keep the explicit receiver mode and ownership rules. Implement current-language corrections without waiting for grammar changes.

Each row below extends the existing API decisions. Verification rows need a regression or a current counterexample. Review rows need a measured choice and a reason to reopen any deferral. Test the original implementation first. Retain the failing case, public examples and cleanup checks. For each group compare matched build and runtime work, review reverse dependencies and record the documented migration. Roll back the dependent callers and lockfiles before reverting the owning contract. A blocked platform or missing timing comparison stays open.

### Phase 0 · Record the starting state

| ID | Area and task | Decision | Required evidence |
|---|---|---|---|
| B0 | All · Post-cleanup baseline and crosswalk | Verify · API-00, API-06 | Pin actual clean and dirty inputs, binaries, LLVM, targets, contracts, generated artifacts, locks and retained failures. Capture before tests and measurements. |
| T0 | Thoth · Compatibility-only integration baseline | Verify · API-00, API-06 | Deferred by request. On resumption, original Thoth pins first, then separate compatibility patch and selected dependency proof. Save contract, generated client, tests and timings before redesign. |

### Phase 1 · Correct observable behavior

| ID | Area and task | Decision | Required evidence |
|---|---|---|---|
| S1 | Standard library · Buffered reads can corrupt a valid UTF-8 line | Verify · API-03 | Split every UTF-8 width across short reads. Preserve prefixes, appended byte counts, CRLF, incomplete EOF and partial-error semantics. |
| W1 | Weft · Optional repeated fields lose later values | Verify · API-06 | Absent, empty, ordered and duplicate lists, invalid second value, query, record and supported headers. Keep scalar path separate. |
| W2 | Weft · An optional dependency can hide a failed factory | Verify · API-06, API-07 | Both optional DI entry points. Only unregistered means absent. Propagate scope, factory and transitive failures exactly once. |
| C1 | Cord · Boolean validity depends on the source | Verify · API-05 boundary | Parse the winning boolean once across all input sources, declarations, negation and precedence. |
| A1 | Validate · A misplaced rule can silently do nothing | Verify · API-06 | Specialization negatives for incompatible and inverted rules, including optional fields. Check generated branches. |
| A5 | Validate + Weft · Fixing one field can reveal an unrelated error on the next request | Verify · API-06, API-18 | After A1, share Validate predicates first. Compare complete and partial requests, unseen fields and exactly-once diagnostics and drops. |
| Q1 | Warp · Declaration order can change which column a filter targets | Verify · API-04 adjacent | Reverse declaration order. Reject field/column ambiguity before select, update or delete SQL. Preserve valid aliases. |
| R1 | Rhift · A frame can start without a truthful way to finish | Verify · API-06 | Distinguish unsubmitted work from real receipts. Cover allocation, flush, execution, submit and retirement faults, safe next begin or teardown. |
| R2 | Rhift · A rejected upload can increase pending bytes | Verify · API-06 | Fail each allocation with empty and populated batches. Preserve staged bytes, operations, offsets and padded data. |
| V1 | Veyl · A rolled-back transaction can leave the new list length | Verify · API-06 | Roll back slots and computed lengths after propagation failure. Check UI side effects and retry. |
| V2 | Veyl · A linear batch can be consumed by the wrong component | Verify · API-06 | Reject foreign and stale batches before writes. Test successful and failed reload, linear consumption and identity. |
| V3 | Veyl · Shrinking a grid can produce an inverted window and revive selection | Verify · API-06 | Grid shrink, regrowth and empty data. Keep range, focus, anchor and selection coherent. |
| V8 | Veyl C ABI · Poison the complete batch on the first bad write | Verify · API-06 | V1/V2 across all C batch participants. Preserve first failure, no partial publication even on late propagation failure. |
| T1 | Thoth · Consumer failure fixtures | Verify · API-06, API-18 | Deferred by request. Resume after T0. Both webhook statuses, merge encoding, Work JSON, report name and role cardinality, failed publication. Keep app fixes separate. |

### Phase 2 · Align SQL and Warp

| ID | Area and task | Decision | Required evidence |
|---|---|---|---|
| Q4 | Warp + std SQL · query_one changes its zero-row contract between layers | Review · API-04, API-06 | With Q1 covered, migrate optional synchronous receivers to query_opt. query_one requires a row, both reject duplicates. Preserve find, async, NULL, cancellation and reuse. |
| Q2 | Warp · Nullable equality can look like a null test | Verify · API-04 adjacent | After Q1, reject null equality and inequality with explicit null-predicate guidance. Preserve placeholders and block unsafe mutations. |
| Q3 | Warp + std SQL · Table metadata has no separate schema component | Review · API-04 adjacent | Separate schema and table metadata from Q4. Quote components independently across four dialects. Preserve literal dots and bulk grammar. |
| Q5 | Warp · Pagination disappears at count and exists | Review · API-04 adjacent | Trial count_matches and has_matches on paginated builders. Keep filter totals, ordering and one-query behavior. |
| Q6 | Warp · Consuming a builder still deep-copies its parameters | Review · API-04, API-07 | After SQL rendering is stable, consume owned parameters, borrow for inspection. Verify identical SQL, order and copy cost. |
| FP01 | std SQL, Warp · Typed domain errors in transactions | Review · API-04, API-18 | Use a local product transaction fixture before an account fixture. Preserve typed rollback, causal SQL phases, retries, unknown commit and once-only post-commit effects. |
| FP08 | Warp · Batch queries and row mapping | Review · API-04 | After Q4, separate scalar mapping and team batching trials. Check 0/1/50 teams, order, access outcomes and transaction consistency. |

### Phase 3 · Align Weft, Validate, serialization and Cord

| ID | Area and task | Decision | Required evidence |
|---|---|---|---|
| A2 | Validate · Blank and trimmed-empty disagree on Unicode | Verify · API-07 | After A5 sharing, unify Unicode blankness and trimming without altering text or allocating. |
| A3 | Validate + Weft · OneOf describes two different sets of allowed values | Verify · API-06 | Compare exact OneOf runtime and generated membership, including spaces, duplicates, empty segments and an empty rule. |
| A4 | Validate + Weft · Trimmed length overwrites bounds on the original string | Verify · API-06 | After A2, separate raw and trimmed bounds. A schema must accept all inputs valid under both rules. |
| W3 | Weft · Media parameters can affect ranking without being matched | Verify · API-06 | Match media parameters before specificity. Reject unsupported distinctions. Verify encoder and Content-Type together. |
| W4 | Weft · A test client default can mislabel a typed request | Verify · API-06 | Request header outranks body helper, which outranks defaults. Cover both call orders and multipart boundaries. |
| FP02 | Weft · One HTTP mapping per domain error | Review · API-18, API-06 | After FP01, try registered domain handlers first. Preserve typed failures, fields, headers and fallback status. |
| FP03 | Weft · Shared actor, context and dependency setup | Review · API-06, API-07 | W1/W2 first. Reuse actor and dependency setup with explicit unavailable behavior, unchanged borrowing and access outcomes. |
| FP04 | Weft · Typed HTTP contracts and capabilities | Review · API-06 | W3/W4 and FP02/03. Compare dispatch, schemas, client types, headers, ETags, statuses and explicit raw exceptions. |
| FP05 | std serialization, Seam · Naming policy and separate Option D trial | Review · API-06 | Separate naming and Option D. Check actual names and collisions. Preserve visibility, directionality, codec priority, generic support and unused-code exclusion. |
| FP06 | std JSON · Checked typed and dynamic JSON composition | Review · API-03, API-18 | After S2, use checked writers for typed and dynamic JSON. Distinguish missing, null, large integers, invalid fragments and failed writes. |
| FP07 | Validate, Weft · Field-only rules and real record hooks | Review · API-06 | A1–A5. Remove only empty hooks. Keep record validation reachable exactly once with field diagnostics and correct length units. |
| S2 | Standard library · JSON lookup and reserialization can disagree about duplicate keys | Verify · API-07 | Before FP06, keep duplicate rejection by default. Align lookup, count, iteration and writing under both keep policies without quadratic scans. |
| C2 | Cord · Occurrences count defaults as if they were typed | Verify · API-05 boundary | C1 first. Count explicit mentions separately from resolved presence, including globals and clusters. |
| C3 | Cord · A missing repeated argument can overwrite a field default | Verify · API-05 boundary | Preserve omitted native list defaults and distinguish explicit empty from absence. Check ownership across parses. |
| C4 | Cord · Two different arguments can own one command-line spelling | Verify · API-05 boundary | Reject spelling collisions across inherited and generated names. Share parser, completion and help traversal. |
| C5 | Cord · Reading a match builds an owned string for a borrowed key | Review · API-05, API-07 | After C1–C4, compare borrowed get_str probes, allocations, generated size and diagnostics. |
| FP12 | Cord, Seam · CLI and settings consistency | Review · API-05, API-06 | C1–C5 and FP05. Prove one real CLI and versioned nested Seam settings with defaults, aliases, help and format diagnostics. |

### Phase 4 · Complete Veyl and Rhift

| ID | Area and task | Decision | Required evidence |
|---|---|---|---|
| V4 | Veyl · Virtual scrolling searches a list it just built | Review · API-06 | V3 first. Interval plus one pin. Preserve old tree on fetch failure and verify row pulls, identity and accessibility. |
| V5 | Veyl · Invalid list updates become successful appends | Verify · API-06 | V1/V2/V8 first. Reject invalid indices, missing and duplicate keys without append or dirty state. |
| V6 | Veyl · A one-row patch pays for unrelated state | Review · API-06, API-07 | Strict rollback and V5 before reducing copies. Compare unchanged and single-row patches. Reject views spanning mutation or reload. |
| V7 | Veyl · Disposed task scopes keep contributing to throttle searches | Review · API-06 | Distinguish reusable cancellation from final disposal. Check retained stamps, stale IDs and delayed completions. |
| R3 | Rhift · A cleanup failure can obscure work that already succeeded | Review · API-06 | R1 first. Prove reachability before changing result types. Force cleanup after submit or resize, never replay submitted work. |
| R4 | Rhift · A whole-texture upload repeats facts and hides the state choice | Review · API-06 | R1/R2 and R3 disposition first. Restrict geometry inference to supported tightly packed 2D uploads. Keep explicit transitions, regions and advanced subresources. |

### Phase 5 · Check standard library and package conventions

| ID | Area and task | Decision | Required evidence |
|---|---|---|---|
| S3 | Standard library · A spawned child has no obvious finish-and-collect operation | Review · API-03, API-07 | Check pipe ownership before blocking. Close owned input, concurrently drain both outputs, then wait. Cover EOF and large streams on Windows and POSIX. |
| S4 | Standard library · Choosing fallible insertion discards the old value | Review · API-07 | Reproduce generic return limitation first. Both maps need owned displaced values, absent versus stored null, allocation failure and drop checks. No workaround type. |
| S5 | Standard library · Changing a duration unit changes the overflow policy | Review · API-07 | Keep duration signatures pending evidence. Verify exact limits, saturation, optional overflow and real timeout sentinel consumers. |
| FP09 | Collections · Ownership of row-to-response conversions | Review · API-07 | After FP08, measure owned row transfer versus copying in a real response, drops, bytes and emitted code. |
| FP10 | Loom · Single root settings binding | Review · API-06 | Trial one Loom root with current facilities, defaults, precedence, unknown keys and redaction. |
| FP11 | std I/O · Failure-safe report and records export | Review · API-03, API-06 | Use an isolated export fixture. Check temporary publication, finalization, digest, DB failure and retries before report then records streaming. Preserve CSV bytes and cancellation. |
| T2 | Thoth tooling · Route-literal SQL lint false positive | Review · API-06 | Deferred by request. On resumption, confirm route-literal misclassification and its owning layer. Keep a real SQL control. No caller encoding trick. |
| T3 | Thoth · Consumer rollout and contract inventory | Verify · API-00, API-06 | Deferred by request. After resumption and pilots, reconcile historical and current routes both ways. Regenerate and type-check client, compare dispatch and OpenAPI, supply isolated patches. |

### Phase 6 · Reconcile decisions and run integrated checks

| ID | Area and task | Decision | Required evidence |
|---|---|---|---|
| D1 | Agni · Reconcile 15 language ergonomics proposals | Review · API-01 through API-18 | Use the register below and current evidence for each decision. Freeze existing spelling before broad edits. |
| D2 | Agni CLI · Command versus executable consolidation | Review · CLI-01, CLI-02 | Compare current tools, delegated command and modular single executable separately. Check installation, routing, flags, editor, daemon, size and startup. Evaluation only. |
| Z1 | All · Integrated verification and handoff | Verify · API-00, API-06, R79–124 | Reconcile all rows and evidence, full integration, documentation, migration and rollback. Keep missing checks visible. |

## Order of decisions

| ID | Priority and decision | Scope, dependencies and exit |
|---|---|---|
| API-00 | P0 before 1.0, establish a baseline | Agni and packages. Pin one source pair, target matrix and tools. Record public signatures, exported views, layouts, symbol sets, generated docs, project graph and consumer checks. Keep legacy Vortex failures separate. Reject new unexplained differences. |
| API-01 | P0 decision before mass method and example edits, gated prototype only | Agni first, then packages and opted-in consumers. Use API-00 and the receiver gates below. If deferred, do broad cleanup once in the existing syntax. |
| CLI-01 | P0 before 1.0, one documented command | Agni distribution and integrations. First agree file versus project selection, tool discovery and exit contracts. Keep a separate compiler and test both entry points. Independent of API-01. |
| API-02 | P1 before 1.0, canonical whole-file reads | Agni filesystem docs, migration and fixtures. Choose `read_file` with `read_file_in`. Review every alias use and hold removal until a separate compatibility decision. |
| API-03 | P1 before 1.0, shared stream operations | Agni, SQL Wire and Weft. Compare bounded reads, interrupted operations and short writes before replacing any loop. Keep policy and async behavior explicit. |
| API-04 | P1 before 1.0, SQL input conventions | Agni, SQL SQLite, Warp and Spool. Decide ten concrete method signatures with binder forwarding and lifetime tests. Preserve the four retired names’ absence, explicit statements and owned async storage. |
| API-05 | P1 targeted ownership pilot | Seam and Cord. A locally reversible change to one completion path first. Measure allocation, cancellation, error and drop behavior before considering argument parsing changes. May follow 1.0 if signatures stay stable. |
| API-06 | P1 before 1.0, package boundaries | Record package/version support for Weft, Warp, Rhift, Seam, Veyl and Cord. Require clean consumers and explicit language and package floors before wide rollout. Keep legacy consumers opt-in. |
| API-07 | P2 guide first | Text, slices, collections, filesystem errors and async. Teach borrowing, allocation and failure conventions. Reopen names only when a measured consumer problem survives the guide. |
| CLI-02 | P3 deferred packaging experiment | Compare a modular single binary with CLI-01 after tool discovery, startup and compiler baselines. No required merger. Self-hosting is a separate future milestone. |

P0 sets a contract. It does not make a new language feature a release prerequisite. API-02 through API-07 can collect evidence and proceed with independent changes while API-01 is under review. Do not combine ownership edits, renames and spelling migrations in the same change. Record an owner, reviewed revision, affected inventory and rollback point at each stage.

## API-01 · receiver decision and execution

**Adopt for gated implementation** of `&self`, `&mut self`, and `self`. The [review](agni-api-cleanup-review.md) records the grammar, exceptions and present behavior. Prefer these spellings in new eligible code only after all gates pass. Maintain acceptance of existing long forms indefinitely. Typed ordinary parameters, destructors, specialized owners, field views, mutable local bindings, `self: own Self` and `pin self: &mut Self` retain explicit types. Reopen owned shorthand only for real demand plus proof at each call boundary. Reopen pin shorthand only after the fixed-value dynamic dispatch discrepancy is resolved and spelling parity demonstrated. No automatic deprecation. Any later removal needs a new compatibility proposal, usage census and separate approval.

**Estimate and risk.** A syntax-only census identified 14,423 handwritten places to review across 738 files after coarse exclusions. Start with three small modules and one package, then narrow the preview using semantic identity. The major risks are changes in generic resolution, visibility of transfer, publication of borrowed fields, inaccurate tooling ranges and older compilers refusing new sources. No edits to production declarations belong in this review.

### API-01a · freeze the comparisons

1. Freeze a clean long-form baseline and isolated prototype branch. Record hashes of both compilers, CLIs, libraries, fixtures and toolchains, target, flags, binary sizes, worker count, cache roots, daemon IDs and host load. Capture a positive and a negative program per context, plus current diagnostics and editor golden files.
2. Use named struct, enum, generic, bound and qualified owners, interface requirements, defaults and implementations, static and async methods and explicit fallbacks. Include an imported alias, a real concrete receiver, associated projections, a callable closure named `self`, typed non-receivers, `var self`, trailing commas and comments. Keep the built-in, drop, malformed and invalid context controls.
3. Record the active language and compiler floor. Require a real package matrix and a large compatible consumer. A failed Vortex graph is a compatibility result. A synthetic project can provide scaling evidence only.

### API-01b · prove one implementation path

Prototype only after authorization in a disposable copy. Compare the long and short spellings on the same compiler. Keep a typed long form control on the baseline. For each case, save accepted or rejected status, diagnostic codes, affected range and declaration that follows an error. Require equivalent normalized signatures, generic substitution, overload choice, visibility, default selection, interface satisfaction and dynamic dispatch eligibility. Preserve explicit `consume self;` and reject accidental double consumption.

Use the following checks on future prototype fixtures. Place each spelling at the same relative path in separate clean roots. For each compiler, target and configuration, set `$compiler` to the selected executable, `$source` to the fixture, `$cache` to an isolated cache, `$output` to the executable path and `$objects` to a separate object directory. The commands show the direct optimized case. For valid fixtures require success at each step, then run and compare the programs. For negative fixtures capture nonzero statuses and compare the expected diagnostic categories, mapping spans back to each spelling.

```powershell
& $compiler check $source --no-daemon --format json --cache-root $cache
& $compiler build $source --no-daemon --opt-level=2 --emit-llvm --cache-root $cache -o $output
& $compiler build $source --no-daemon --opt-level=2 --emit-obj --cache-root $cache -o $objects
```

Add paired cases to the conformance drivers. Run the following suite checks once per configured build from the repository root. Set `$build` to the matching CMake build directory. For multi-configuration builds, add the matching selector such as `-C Release` to every CTest command. Inspect discovery before running the suite. Require all six conformance shards, eight IR sink shards and the named standalone tests below. Check each exit status before continuing.

```powershell
$selection = 'conformance|ir-sink-equivalence|receiver-view|pinning|async|cancel|borrow|contract-cards|formatter|lsp|editor-grammars'
ctest --test-dir $build -N -R $selection
ctest --test-dir $build --no-tests=error --output-on-failure -R $selection
python -I scripts/check-editor-grammars.py --vscode
```

Require `l-own-8-receiver-view`, `l10-4-pinning-matrix`, `l10-5-async-borrow-defer`, `l10-7-cancellation`, `l5-4-contract-cards`, `formatter`, `lsp-incremental` and `editor-grammars`. Record every failed, missing or skipped check. CTest permits an editor skip when dependencies are missing. Require the direct grammar check to succeed with the declared dependencies installed. Count a skipped gate as open.

For libraries use exported C wrappers and compare symbol tables, calling conventions, layouts and headers on Windows x64, Linux x64 and macOS arm64. Preserve raw input and output. Compare normalized IR, code generation unit membership, optimizer copies and native instructions. Strip only documented source offsets, debug records and build paths. A source edit can redistribute functions and affect optimized code even when the program returns the same value and the executable size stays constant. Explain every remaining difference, including work counts, code size, stack space and frame fields.

### API-01c · equivalence gates

- [ ] **Safety.** Require matching Copy reads and move-only transfer, conflicting and escaping loans, unsafe field access, field moves and drops on normal, error and early return. Check linear obligations, invalid interface receivers and pin violations. Cancel before the first poll and after suspension. Compare borrow release, deferred work, frame cleanup and the observable result with the long-form control. Dropping a suspended task must never synthesize successful completion. Preserve existing shield and checkpoint semantics. Verify side effects and exact drop counts with a deliberately failing control. Preserve same-package inferred views and explicit external contracts using two packages, typed defaults, `from self` and `from self.field`.
- [ ] **Runtime.** Compare allocator-positive controls, allocation counts and bytes, copies, synchronization, indirection, dispatch, destructor paths, async frame size, binary size, latency tails and throughput. Require no added cost or measurable slowdown. Preserve ABI and semantic fingerprints independently of file and debug hashes.
- [ ] **Build time.** Measure baseline long against prototype long, prototype long against prototype short, then baseline long against migrated prototype. Keep hardware, flags, dependencies, concurrency and workloads fixed within each pair. Use separate cache roots and daemon identities for each arm. Use receiver-heavy and unrelated modules, representative packages and a real large app. Run Release, one fixed worker configuration, O0 and O2, direct and daemon. Rotate order, warm up separately and preserve every sample. Use at least five measured pairs, ten or more for edits and additional pairs when noisy.
- [ ] **Incremental behavior.** Measure clean check and build, warm no-op, private edit, spelling-only change, true receiver-mode change and new generic instance separately. Keep a source refresh on a spelling edit. Require no false downstream semantic invalidation. A real mode edit must invalidate dependent callers and expose an intentional invalid call. Compare diagnostics, output, objects and executable with fresh builds in a separate run. Use direct `--verify-incremental` and independent fresh direct comparisons for the daemon.
- [ ] **Analysis.** Use the [incremental runner](../../benchmarks/everyday/incremental.py) rotation and isolation for the new fixtures. Extend its workload explicitly in the prototype. Its two-module stock input alone cannot prove receiver parity. Keep ordinary elapsed time separate from counters, traces, sanitizers and verification. Report raw samples and paired deltas, medians, IQR, worst case and uncertainty per workload. Also report parser cost, peak RSS, checked bodies, borrow work, instantiations, affected partitions and sizes. F4 limits are 1% on synthetic edits and 5% on borrow-heavy checks. Investigate any reproducible loss, including one inside these limits. Never offset a regression with an unrelated improvement. Unresolved intervals stay open. Exclude the cancelled exhaustive timing sweep.

### API-01d · tools and migration

Require formatter idempotence on both spellings, comments and malformed declarations. Check Tree-sitter and TextMate scopes, LSP hover, completion, signature help, parameter indexing, tokens, rename, navigation and fix ranges. Check source and normalized signatures, rendered HTML, JSON, public documentation, generated indexes, examples, COM and other binding generators. A receiver must appear once in the declaration and never become a caller-supplied completion placeholder. Use the existing error registry and reviewed edits. Retain old syntax in generator output until the generator's consumers support the new floor.

Extend the [migration engine](migrate-fixit-engine.md) with a separate reviewed migration ID. Require preview and explicit apply. Edit the first parameter's token span only when resolved owner and mode match the canonical expansion and no comment would be displaced. Skip ambiguous, generated, inactive, specialized, conditional and invalid declarations, imported dependencies and unmatched tool versions. Report skips by reason. Validate each preview against a clean semantic recheck and confirm that applying twice produces an empty second diff. Fail closed on concurrent edits. Keep exact preimages for rollback.

### API-01e · stage adoption or stop

Pilot on Duration, String and ArrayList with an opt-in package. Require old source with old and new tools, mixed spellings with new tools, and an actionable version diagnostic for new source presented to old tools. Test project, standalone, workspace, package lock, editor, debugger, direct and daemon paths. Publish no migrated package until its minimum toolchain is available and enforced. Sequence the stdlib, packages and consenting applications separately. Restore source preimages and the last compatible pins before reverting tool support. Keep grammar acceptance if consumers already depend on it. Stop at any unmet gate and continue unrelated API and CLI cleanup using long forms.

## Independent rollout

1. **Evidence and decisions.** Close API-00, record API-01 scope or deferral, settle CLI-01 routing and the source compatibility window. Keep existing migration and release guides current.
2. **Small pilots.** Preview API-02 call replacements and API-03 loop equivalence. Test API-04 on concrete SQLite statements in isolation. Measure API-05 on one callback. Publish no source changes from this planning pass.
3. **Coordinated rollout.** Use a minimum compiler version, immutable paired validation, old/new tool tests, a fresh offline consumer and separate package versions. Keep docs, fix previews and rollback to previous sources and lockfiles together. Do not silently rewrite third-party or generated code.
4. **After adoption.** Review breakage, diagnostics and performance per target. Resolve real compatibility issues before proposing removals. Defer CLI-02 and renaming for aesthetics until their separate evidence exists.

## Source cleanup decisions before 1.0

This is the execution plan for the [fifteen-item review](agni-api-cleanup-review.md). **Prototype** is a decision to investigate. API-01 retains its earlier gated recommendation. An experiment must clear all the relevant gates before any source rollout. Neither a prototype nor an API migration blocks stabilization. The existing command routing and executable decisions remain CLI-01 and CLI-02. Do not couple them to these edits or to self-hosting.

| Order and ID | Decision, owner and dependency | Acceptance, fallback and reason to revisit |
|---|---|---|
| P0 · API-10 | Agni checker, manual and package maintainers. Adopt the current bare owner wherever inherited constraints permit. Decide with API-01 before changing signatures. | Check the linear and non-linear calls to all 35 apparent repetitions, additional bounds, const arguments, alias use, shadowed method parameters and interface-qualified names. A new admissible call fails the migration. Retain typed constraints and revert the affected declarations. |
| P0 · API-08a | Agni language and editor teams, then packages. Prototype bare same-name fields after API-00. Decide alongside API-01 and API-10. | Lower only the existing initializer's single bare name. Require paired name-resolution, missing/duplicate-field, privacy, default, contextual and rename tests below. No optional-field inference. If a label cannot be renamed independently, keep expanded fields. |
| P0 · API-08b | Separate compiler experiment after API-08a. Prototype `move name` with the same limits. Compare with ordinary shorthand alone. | Exercise active loans, partially moved values, generic linear resources, early failure, destructor order and cancellation. A lost obligation or extra move rejects the extension. Keep `name: move name` independently usable. |
| P1 · API-11 | Agni and packages. Adopt existing contextual literals after API-08 scope is fixed or deferred. | Recheck the [five-module pilot](agni-api-cleanup-review.md#contextual-construction--api-11-item-06) as a combined graph across targets. Match each inferred owner against the original constructor and keep nested, generic or distant types explicit. Revert per literal if type, diagnostics or readability change. |
| P1 · API-09 | Agni formatter, editor and package maintainers. Adopt bounded existing groups independently of APIs. | Preserve the ordered list of resolved imported names and graph edges. Require idempotent layout and working per-leaf fixes before an automated sweep. Leave comments, conditional runs, long groups and ambiguous aliases untouched. Restore the original run on any difference. |
| P1 · API-12 | Agni lint and both libraries. Adopt existing verified return-move fixes after stabilization. | Start with a value, projection, optional, result and match. Verify AS-04, captures and active loans, diagnostics and exact drops. Roll back the individual edit if resolution or lifetime changes. Do not apply a text substitution. |
| P1 · API-18 | Agni, Weft and SQL maintainers. Adopt verified adapters and direct propagation only. Review before API-13. | Replay the 13 package candidates. Require the same first failure, cause, mapping order, cleanup, lazy behavior and borrowed outputs. Keep branches that log, recover, retry or change ownership. Restore the branch on any behavioral difference. |
| P1 · API-16 | Agni manual and Seam. Adopt contextual `fn` closures, reject both alternatives omitting `fn`. | Compare two inferred and two explicitly typed callbacks with capture and lifetime controls. Retain annotations if resolution depends on nonlocal context. Only reopen a grammar proposal after real contextual use grows beyond the three observed literals and an independent reading trial demonstrates an advantage over `fn`. |
| P2 · API-13 | Agni control flow and Weft. Keep LD-034 in force. Defer optional binding syntax. No loop or coalescing extension. | After API-18, require recurring guards in at least two independent current consumers, a measured advantage over adapters and explicit branching, and a precise one-evaluation rule. Start with one isolated diverging binding if reopened. Keep the old spelling if any path reaches the next statement without a value. |
| P2 · API-14 | Agni fallible returns. Keep explicit success. Defer bare return and reject implicit success at a closing brace. | Reopen bare return only after a trial on the observed signatures shows fewer mistakes, with no confusion across aliases, nested Results, closure types or generic substitution. Keep missing-return and cancellation controls. |
| P2 · API-15a/b | Agni declarations. Reject grouped parameters. Defer grouped fields. | Reopen parameters only with a grammar that still diagnoses the omitted-type mistake and a measured readability gain outside graphics. For fields require independent tooling operations and equal layouts, plus a positive trial on both a plain vector and a mixed-visibility struct. No paired rollout. |
| P2 · API-17 | Agni module system and std maintainers. Defer a curated explicit facade. Reject automatic imports. | Pilot a disposable explicit facade only after API-09 if real import burden remains. Require cold dependency counts, snapshot size, cycles, collisions, freestanding and tiny-client baselines, and bounded incremental invalidation. Keep the implementation paths. Remove the facade and restore imports if the experiment fails. |
| P1 · API-02 through API-07 | Existing library decisions cover item 15. Settle new public names, ownership and compatibility policy before 1.0. | A naming guide can land independently. Change a public symbol only with a reviewed old/new signature map, resolved client count, version policy, reversible caller and lock update, and performance and contract evidence. Do not infer behavioral equivalence from a similar name. |

### Reproducible acceptance sequence

1. **Freeze and distinguish.** Pin two source trees, generated sources, tool hashes and a prior compatible release. Publish a row for every affected declaration, call or initializer key and the reason for every exclusion. Use a single parser and resolver. No textual replacement across files. Save full baseline diagnostics, labels, inferred types, symbol visibility, dependency edges and interface fingerprints. Agree on API-01, API-08 and API-10 scope before mass method, example or initializer edits. A deferral freezes the existing form for that pass.
2. **Prototype one dimension at a time.** Keep API-01, API-08a and API-08b on independently reversible changes. Retain the explicit grammar. For each accepted convention first execute a before/after test with today's compiler. For each syntax experiment run equivalent long/short examples and paired errors. Require equal results and categories, including malformed recovery, shadowing, privacy and package boundaries. Run the API-01b conformance, borrowing, cancellation and editor checks and the five stabilization tests below. Include a negative control that intentionally changes each asserted invariant.
3. **Verify costs independently.** Apply every API-01c comparison to each item. Exercise a tiny unrelated program, a receiver-heavy stdlib module, a borrow-heavy fixture, two packages and a compatible large consumer. Use an edit to a real public type or bound in addition to the spelling edit. Compare canonical signatures and semantic fingerprints, normalized IR, optimized instructions, layouts, exported C symbols and calls, debug line mapping, stack, frames, copies, allocations, throughput and tail latency. Check partition membership and optimizer copies before classifying any change as location-only. Benchmark old compiler on old code versus new compiler on old code, both forms on the new compiler, then old versus fully migrated. For a convention-only change the compiler stays fixed. Collect build wall times, peak RSS, counters and correctness in separate runs. Record at least five matched samples per case and ten for edits, increasing the sample for wide intervals. A repeatable slowdown demands investigation even inside F4. An unresolved limit or missing proof blocks rollout.
4. **Make migration safe.** Parse with the production parser, resolve each occurrence and affect one file per dry-run diff. Include the original SHA, preview edits and their inverses. Keep comments with their declarations, require a zero-change second run and recheck the whole graph. Preserve ordinary identifier meanings. Verify navigation, references, separate field and binding renames, completion, hover, signatures, diagnostic ranges and code actions in LSP, formatter round trips, docs, manual, both editor grammars, binding generation and mixed input. Update generators first when appropriate. Skip generated, ambiguous, specialized, malformed or partially analyzed input until verified. A stale input must fail without changing files.
5. **Pilot and roll back.** For the first coordinated rollout trial, start with `stdlib/std/net/async_tcp.agni`, Cord's `src/tui.agni` and SQL Wire's `src/async_sql/tds.agni`. The earlier contextual-construction checks covered these three modules and two others individually. Add ArrayList for linear bounds, Seam for captures and Weft for control flow. Keep separately measured edits, then combine compatible previews once per file and rerun. Check old compiler plus old source, new compiler plus both, and old compiler plus proposed syntax for a clear minimum-version diagnostic. Publish no new syntax in package sources until consumers can select a compatible toolchain. Keep reversible source patches and matching lockfiles. Roll back sources before tools. Any removal of accepted syntax requires a separate compatibility decision.

### Stabilization checks for step 2

Use the matching configured build. Verify discovery before running the tests. Require all five names and successful execution.

```powershell
$stabilization = '^as(03|04|06|07|11)-'
ctest --test-dir $build -N -R $stabilization
ctest --test-dir $build --no-tests=error --output-on-failure -R $stabilization
```

The registrations are `as03-dead-surface`, `as04-lint-and-fix`, `as06-package-consumers`, `as07-empty-slice` and `as11-params-regression`. The AS-06 registration sets `AGNI_TEST_NO_LOCALDB=1`. Record database-backed checks separately when their behavior is in scope. A passing consumer build alone cannot establish live database behavior.
