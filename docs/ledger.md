# Code decision index

This index covers the decisions cited by compiler, tool and library
code, tests and public documentation. Each note is a short editorial summary.
The linked source gives the original wording and the reasoning behind it.
Look up a number with Find. Gaps in the sequence are intentional. The
[language specification](Agni_Language_Spec.md) governs current behavior.
The [language decision ledger](architecture/language-decision-ledger.md)
tracks subsequent choices with LD numbers. Short references such as D2.6
in that review name design sections.

The documentation consolidation removed many separate design records.
The original decisions lived in separate documents in the last tree before
that change, `b31ab6d2dc`. The closing async section cites a later proposal.
The [historical records](history.md) also cover references by file name.
Later changes can supersede these decisions. For example,
D1088 records a restriction on loans across suspension. D1127 proposes a
way to relax it by tracking stable addresses.

Some ranges span several projects. The async v2 design cites D1057–D1091.
Within that range, D1065–D1079 came from the Rhift language needs document.
The async records occupy D1057–D1064 and D1080–D1091.

Run `python -I scripts/check_rationale.py` to check references in a source
archive. With a full clone, add `--verify-history` to check every link
against the original line.

## Documentation consolidation

| Record | Decision and rationale |
| --- | --- |
| [D1](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/docs-consolidation.md#L10) | Index the documents so link checks can find stale references. |
| [D2](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/docs-consolidation.md#L11) | Move readers to live files when archiving old material. |
| [D3](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/docs-consolidation.md#L67) | Fold addenda into the specification to resolve overlapping requirements. |
| [D4](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/docs-consolidation.md#L105) | Condense completed design work for readers while retaining its history. |
| [D5](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/docs-consolidation.md#L112) | Leave active design documents in place until their phase ends. |

## LLVM and build performance

| Record | Decision and rationale |
| --- | --- |
| [D19](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1b-plan.md#L22) | A function table lets the compiler load LLVM at runtime. |
| [D20](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1b-plan.md#L28) | Ship matching declarations so a build uses the pinned LLVM API. |
| [D21](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1b-plan.md#L34) | Write textual IR only on request to avoid routine disk traffic. |
| [D22](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1b-plan.md#L37) | Parse the textual result independently to compare both backends. |
| [D23](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1b-plan.md#L43) | Compare paired generation and object timings against a baseline that accounts for compiler startup cost. |
| [D24](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1b-plan.md#L47) | Report an LLVM fatal error before the process exits. |
| [D25](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1b-plan.md#L51) | Accept the missing address-significance table because the target linker configuration does not rely on it. |
| [D26](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1b-plan.md#L56) | Flatten nested direct results to keep their register layout stable. |
| [D27](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/fast-builds-p1b-capi-audit.md#L14) | Track literal identity in each IR writer so both choose the same extensions. |
| [D28](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/fast-builds-p1b-capi-audit.md#L26) | Represent attributes structurally so LLVM can distinguish strings and enum values. |
| [D33](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1c-plan.md#L25) | Split unoptimized builds by module and keep whole-program optimization together. |
| [D34](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1c-plan.md#L27) | Use hidden external linkage for symbols referenced from other units. |
| [D35](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1c-plan.md#L32) | Keep IR files separate and concatenate them in a deterministic order for comparisons. |
| [D36](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1c-plan.md#L34) | Distribute large modules across stable buckets to bound recompiled work. |
| [D37](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1c-plan.md#L36) | Limit parallel work by available CPU threads and the number of code generation units. |
| [D38](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1c-plan.md#L40) | Separate single-worker CPU cost from the elapsed time saved by parallelism. |
| [D39](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1c-plan.md#L42) | Pin the hash implementation to keep file fingerprints reproducible. |
| [D40](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1c-plan.md#L45) | Share objects across output slots while retaining per-slot manifests. |
| [D41](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1c-plan.md#L49) | Include compiler, LLVM and target identity in each object key to prevent stale reuse. |
| [D42](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1c-plan.md#L52) | Track missing file lookups as inputs because a newly present file can change the build. |

## Integer semantics and borrow limits

| Record | Decision and rationale |
| --- | --- |
| [D44](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/int128.md#L37) | Use a wider intermediate for constant arithmetic on 128-bit values. |
| [D45](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/int128.md#L42) | Ship the runtime helpers required by wide operations. |
| [D47](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/int128.md#L49) | Charge two register words for a 128-bit result to avoid an unexpected indirect return. |
| [D48](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/int128.md#L50) | Check shifts in the count type to avoid truncating a large count. |
| [D49](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/int128.md#L53) | Apply wrapping behavior consistently at every width. |
| [D50](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/int128.md#L54) | Optimize runtime helpers independently so debug callers still get fast arithmetic. |
| [D51](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/int128.md#L55) | Report overflow when converting a large unsigned value rounds to infinity. |
| [D52](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-stopgap.md#L25) | Give small functions a minimum analysis budget and scale larger budgets by source size. |
| [D53](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-stopgap.md#L28) | Let users adjust the work limit without changing compiler builds. |
| [D54](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-stopgap.md#L31) | Separate correctness tests over the work limit from tests of the limit itself. |

## Build reuse and debugging

| Record | Decision and rationale |
| --- | --- |
| [D55](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1c-plan.md#L56) | Internal linkage permits whole-program optimization within one unit. |
| [D56](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1c-plan.md#L60) | Limit crash containment to participating threads. |
| [D58](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1c-plan.md#L68) | Restrict access to the key used to authenticate the local cache. |
| [D59](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1c-plan.md#L74) | Skip the object cache for IR requests so the requested output is always written. |
| [D60](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1c-plan.md#L77) | Retain recent manifest entries so switching configurations can reuse prior work. |
| [D61](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1c-plan.md#L80) | Bound manifest reads according to the size of the build. |
| [D62](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1c-plan.md#L85) | Verify ownership and permissions before reusing a key. |
| [D63](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1c-plan.md#L95) | Allow concurrent key replacement to produce cache misses instead of trusting mismatched entries. |
| [D64](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1c-plan.md#L102) | Give the input manifest an independent authentication domain and canonical encoding. |
| [D65](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1c-plan.md#L105) | Separate cache slots by requested output. |
| [D66](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1c-plan.md#L109) | Include toolchain, environment and options in the input context to detect changed builds. |
| [D67](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1c-plan.md#L113) | Record the units returned by the loader so the manifest captures every source read. |
| [D68](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1c-plan.md#L116) | Bypass the fast path when checks or requested outputs require real compiler work. |
| [D69](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1c-plan.md#L120) | Preserve diagnostic order by reading the source plan first. |
| [D70](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1c-plan.md#L123) | Check unchanged builds in the project tool to avoid launching the compiler. |
| [D71](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1c-plan.md#L129) | Track compiler file identity so replacing the tool invalidates the manifest. |
| [D74](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L58) | Display tagged payloads as a union of variant records in both debug formats. |
| [D75](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L61) | Abstract debug hooks so both IR writers can preserve source locations. |
| [D76](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L64) | Include debug and sanitizer options in keys to keep dissimilar objects separate. |
| [D77](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L67) | Require debugger coverage on each supported host. |
| [D78](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L69) | Compare executable sections directly to detect debug information changing machine code. |
| [D79](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L72) | Enable full debug information by default after checking the code generation cost. |
| [D81](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L76) | Use LLVM instrumentation pipelines for address checks and fuzz coverage. |
| [D82](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L78) | Capture each instrumented link command to select the matching runtime. |
| [D83](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L81) | Adapt byte slices to the fuzzing entry point so ordinary functions can be targets. |
| [D84](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L83) | Exercise sanitizer detection using a runtime fault without requiring foreign code in the test. |
| [D85](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L85) | Use the configured LLVM symbolizer to resolve addresses consistently. |
| [D86](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L87) | Capture native frames with the host facilities and include unwind metadata. |

## Reproducible gates

| Record | Decision and rationale |
| --- | --- |
| [D87](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-stopgap.md#L35) | Calibrate budget refusal time against the actual debug analysis rate. |
| [D88](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/gate-speed-t1.md#L48) | Limit the largest routine benchmark to unoptimized builds to keep run time practical. |
| [D89](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/gate-speed-t1.md#L50) | Limit simultaneous heavy suites to avoid CPU contention. |
| [D90](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/gate-speed-t1.md#L54) | Include tracked and nonignored untracked files so the Linux mirror sees local edits. |
| [D92](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/gate-speed-t1.md#L61) | Index benchmark results by tool and host rather than copying measurements. |
| [D93](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/gate-speed-t1.md#L67) | Flag results near the budget for further measurement. |
| [D94](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/gate-speed-t1.md#L72) | Reuse matching reference builds for the phase-end compiler comparison. |
| [D95](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/gate-speed-t1.md#L74) | Require an explicit override when the harness cannot verify the Windows host is idle. |
| [D96](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/gate-speed-t1.md#L78) | Use a fixed fuzz run count to keep coverage independent of machine load. |
| [D97](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/gate-speed-t1.md#L81) | Keep the benchmark schema version when extending it with optional settings. |
| [D99](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/gate-speed-t1.md#L86) | Include heavy Windows processes in contention checks for Linux measurements. |

## Ownership and generics

| Record | Decision and rationale |
| --- | --- |
| [D100](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-stopgap.md#L40) | Account for work already spent on a rejected function. |
| [D104](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L70) | Reuse checked syntax in the control-flow graph to keep statement semantics aligned. |
| [D105](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L73) | Share unchanged analysis states to reduce copying and join cost. |
| [D106](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L76) | Check scaling at two input sizes to detect nonlinear borrow work. |
| [D107](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L80) | Retain a per-body work meter to bound pathological cases. |
| [D108](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L83) | Use an independent reference implementation to detect errors shared compiler paths would miss. |
| [D109](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L88) | Distinguish a definite loan conflict from a possible conflict at a join. |
| [D110](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L91) | Allow partial moves when no custom destructor requires the whole value. |
| [D113](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L99) | Carry the loans in borrowed records along with the value. |
| [D114](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L102) | Give generic arguments a canonical representation to distinguish instances. |
| [D115](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L105) | Check a generic body using only its declared bounds. |
| [D116](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L109) | Emit instances in consuming units and let the linker combine duplicates. |
| [D117](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L114) | Bound instantiation using existing representation limits. |
| [D118](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L117) | Require a unique method name per receiver to avoid ambiguous calls. |
| [D121](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/generics-borrowing.md#L38) | Represent implicit copying as a compiler-checked capability. |
| [D122](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/generics-borrowing.md#L47) | Distinguish parameters that admit borrowed types from ordinary owned parameters. |
| [D123](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/generics-borrowing.md#L58) | Keep returned-borrow defaults consistent between generic and concrete signatures. |
| [D124](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/generics-borrowing.md#L64) | Require an associated type to respect its declared ownership constraints. |
| [D126](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/generics-borrowing.md#L90) | Check generic code once so instantiation cannot introduce new ownership requirements. |
| [D128](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/generics-borrowing.md#L107) | Compare callables exactly to avoid implicit variance. |
| [D129](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/generics-borrowing.md#L112) | Reserve the mutable receiver throughout argument evaluation under the original call rules. |
| [D130](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/gate-speed-t1.md#L90) | Hash the working path to distinguish similarly named Linux mirrors. |
| [D132](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/gate-speed-t1.md#L96) | Isolate timing-sensitive sanitizer tests from concurrent build gates. |
| [D137](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/gate-speed-t1.md#L120) | Exclude the WSL host process when measuring unrelated Windows load. |
| [D139](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/gate-speed-t1.md#L133) | Keep a separate log for each gate process to make failures traceable. |
| [D141](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L129) | Charge for each symbol examined at a loop head. |
| [D142](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L133) | Separate landing the new engine from subsequent scaling work. |
| [D144](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L144) | Set the work slope from measured examples while preserving a fixed minimum. |
| [D148](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L172) | Track outstanding results in storage so borrowing does not discharge an obligation. |
| [D149](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L184) | Restore the result obligation when mutable access may replace the value. |
| [D151](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L193) | Fix the borrow fuzzing workload for repeatable phase-end coverage. |
| [D152](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L199) | Account for instrumentation overhead in thread-sanitized tests. |

## Sparse borrow checking

| Record | Decision and rationale |
| --- | --- |
| [D154](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L115) | Index potential loan holders so lookups can skip unrelated locals. |
| [D155](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L123) | Trace liveness backwards from each use to its definitions. |
| [D156](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L134) | Keep the dense representation behind an interface for comparing engines. |
| [D159](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L153) | Split a local version into its ordinary facts and loan region. |
| [D160](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L884) | Start with dense regions and measure whether sparse propagation is needed. |
| [D161](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L885) | Report monotone failures early and check regions after convergence. |
| [D162](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L886) | Validate by recomputing outputs to avoid maintaining change notifications. |
| [D165](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L889) | Track one held set per value and derive certainty for diagnostics during replay. |
| [D166](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L890) | Use conservative definitions to cover writes that syntax alone misses. |
| [D167](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L891) | Require evidence on every loop back edge before sharing facts. |
| [D169](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L893) | Allow a changed outcome only in designated work-budget tests during the engine switch. |
| [D171](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L74) | Compare decisions per body so a change in one function cannot hide behind another error. |
| [D172](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L78) | Preserve loan identity when interning paths and sets. |
| [D173](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L81) | Version locals on each assignment including partial field updates. |
| [D174](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L84) | Estimate indirect writes with an initial alias analysis. |
| [D175](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L88) | Use the loop forest to compute liveness across back edges. |
| [D176](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L91) | Retain the dense scheduler as an independent comparison path. |
| [D177](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L94) | Measure sparse work directly and recalibrate the existing per-body limit. |
| [D181](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L162) | Allow extra CPU time for the nested loop budget fixture. |
| [D182](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L168) | Replay rejected bodies in the dense engine for consistent diagnostics. |
| [D183](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L175) | Inject a replay failure to test the error path. |
| [D184](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L179) | Continue charging replay work to the same function budget. |
| [D185](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L1031) | Cache exit results alongside an exact index instead of delaying updates. |
| [D186](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L1033) | Mask stale references during operations that observe or merge state. |
| [D187](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L1035) | Follow only unambiguous successor chains when sharing exit facts. |
| [D188](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L1037) | Fall back to a complete dense result if the addressing analysis missed a local. |
| [D189](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L1039) | Use strict state equality so stale values may cost extra work without hiding a difference. |

## Measurement and editor behavior

| Record | Decision and rationale |
| --- | --- |
| [D190](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/gate-speed-t1.md#L144) | Isolate building the fuzz harness from other heavy jobs. |
| [D194](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/gate-speed-t1.md#L166) | Count build subprocesses in CPU measurements on both hosts. |
| [D195](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/gate-speed-t1.md#L178) | Separate CPU measurements from wall tests needing an idle machine. |
| [D196](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/gate-speed-t1.md#L184) | Isolate fuzz execution after the other build workloads. |
| [D197](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/gate-speed-t1.md#L190) | Share the adjustment for CPU overhead across sanitizer runs. |
| [D198](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/gate-speed-t1.md#L195) | Account for unstable CPU measurements under Linux host contention. |
| [D201](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L82) | Recover by declaration and suppress follow-on errors from invalid input. |
| [D202](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L85) | Preserve the first error and its source location when adding recovery. |
| [D203](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L88) | Use the same syntax recovery in the command line and editor. |
| [D204](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L90) | Bound reported errors separately for files and open documents. |
| [D206](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L93) | Follow the input's first newline and default to LF when none is present. |
| [D207](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L95) | Fall back to scope completion if the probe name is already in use. |
| [D208](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L97) | Preserve Markdown in documentation comments for editor display. |
| [D209](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L98) | Measure editor latency near the middle of a large dependency graph. |
| [D210](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L112) | Pair wall-clock comparisons under an exclusive benchmark lease. |
| [D212](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L116) | Use a single analysis worker and serve positions from the requested version. |
| [D213](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L118) | Index source roots of packages in the open workspace. |
| [D214](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L121) | Reject renames that would introduce invalid names or collisions. |
| [D215](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L124) | Offer distinct actions for each valid repair candidate. |
| [D216](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L127) | Require explicit test initialization before exposing analysis probes. |
| [D219](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L135) | Make grammar tests report missing optional dependencies. |
| [D220](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L137) | Extend standard token types with language-specific modifiers. |
| [D221](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L139) | Show inferred types and omit redundant parameter hints. |
| [D222](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L141) | Catch recoverable errors only in their own source file. |
| [D223](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L143) | Keep the first declaration usable after a duplicate. |
| [D224](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L145) | Invalidate a whole declaration to avoid reporting errors based on an incomplete type. |
| [D227](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L153) | Continue loading and checking the parts of an entry file that parsed. |
| [D230](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L168) | Reduce grammar tests' dependence on how operator tables are stored. |
| [D232](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L179) | Prioritize prefix matches when capping completion results. |
| [D234](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L190) | Display documentation after the declaration in hover results. |
| [D235](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L197) | Check the supplied arguments of incomplete calls to support editing. |
| [D236](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L200) | Derive ranges from a tolerant scan so malformed syntax can still be folded. |
| [D237](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L204) | Use recognizable names in place of internal package identities. |
| [D238](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L215) | Offer type completion in every syntactic type position. |
| [D239](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L220) | Reuse project context under a canonical manifest root. |
| [D240](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L234) | Give the worker immutable snapshots to avoid combining different edits. |
| [D241](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L244) | Start an incremental recheck from the last completed analysis of that document. |
| [D242](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L259) | Track the creating unit so type names use the right spelling context. |
| [D243](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L266) | Reset interning on recheck to bound retained type names. |
| [D244](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L273) | Distinguish completed analyses from full analyses in work counters. |
| [D245](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L281) | Enter analysis separately at each indexed source root. |
| [D246](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L289) | Advance the workspace generation whenever a build input changes. |
| [D247](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L295) | Identify a declaration by its canonical file and span across analysis instances. |
| [D248](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L300) | Bound symbol queries and match them without ASCII case differences. |
| [D249](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L304) | Select workspace folders with fallbacks for older clients. |
| [D250](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L309) | Limit rename edits to matching references so aliases keep their own names. |
| [D251](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L316) | Use resolved identifiers to avoid guessing semantic classifications. |
| [D252](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L322) | Derive hints from the open document's analysis to avoid extra probes. |
| [D253](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L329) | Send a versioned edit when the client can check the document version. |
| [D254](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L339) | Offer separate return-source choices for ambiguous borrows. |
| [D256](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L356) | Keep a separate reusable analysis for editor probes. |
| [D259](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-r3d.md#L101) | Skip borrow checks during completion probes because ordinary edits already request them. |
| [D260](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-r3d.md#L103) | Export optional plain borrow facts without coupling analysis to an editor. |
| [D261](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-r3d.md#L106) | Show loan regions through standard document highlights. |
| [D262](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-r3d.md#L107) | Report layout and padding for the selected target. |
| [D263](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-r3d.md#L108) | Share the manual's explanation text with the command line. |
| [D264](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-r3d.md#L109) | Point diagnostic descriptions at the relevant manual anchor. |
| [D265](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-r3d.md#L111) | Use the project tool for editor run and test actions. |
| [D266](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-r3d.md#L113) | Use source spellings for names in diagnostics and hover. |
| [D267](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-r3d.md#L114) | Mark checks as partial when only the parsed portions were checked. |
| [D268](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-r3d.md#L115) | Combine performance gates with an explicit editor usability review. |
| [D270](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-r3d.md#L117) | Limit probe body checks to the scope needed by the request. |
| [D272](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-r3d.md#L126) | Reuse the base disk view during an editor probe. |
| [D275](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-r3d.md#L140) | Prefer a chapter section over a generic index entry when linking help. |
| [D277](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-r3d.md#L149) | Normalize names when combining compiler diagnostics. |
| [D278](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-r3d.md#L156) | Offer return stubs when a suitable value can be constructed. |
| [D282](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-r3d.md#L186) | Record the reads that actually keep a loan live. |
| [D285](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-r3d.md#L205) | Start Zed tasks in the edited file's directory. |

## Debug formats and documentation

| Record | Decision and rationale |
| --- | --- |
| [D287](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L92) | Map debug metadata flags to the behavior available through the LLVM C interface. |
| [D290](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L103) | Distinguish uninstalled debugger tools from a failing debug session. |
| [D292](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L109) | Run optional external debuggers separately from the main build gates. |
| [D293](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L114) | Represent subroutine types through the LLVM debug builder. |
| [D294](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L116) | Keep debug level and path remapping under explicit compiler control. |
| [D295](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L124) | Account for character display when testing byte values in a debugger. |
| [D296](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L128) | Reflect actual enum payload offsets in debug information. |
| [D297](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L134) | Scope the original debug representation to callable forms supported at that time. |
| [D298](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L141) | Delay changing the development default until the debug checks pass. |
| [D300](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/manual.md#L143) | Run documentation examples under CTest with a standard-library Python runner. |
| [D301](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/manual.md#L145) | State the expected compile or execution outcome on each example. |
| [D302](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/manual.md#L148) | Keep examples self-contained so readers can copy the source. |
| [D305](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/manual.md#L153) | Match failing examples by diagnostic code to allow wording changes. |
| [D307](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-doc.md#L156) | Ship a built-in documentation renderer so users do not need Python. |
| [D308](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-doc.md#L158) | Diagnose broken references in user documentation as well as library code. |
| [D309](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-doc.md#L159) | Make documentation checks explicit during development and mandatory for publication. |
| [D310](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-doc.md#L161) | Preserve unsaved documentation in editor previews. |
| [D313](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-doc.md#L166) | Associate failure descriptions with named enum variants. |
| [D316](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-doc.md#L172) | Accept unnamed failure descriptions for errors without enum variants. |
| [D317](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-doc.md#L174) | Define which public declarations require documentation. |
| [D318](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-doc.md#L177) | Build documentation data only after source and documentation checks. |
| [D319](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-doc.md#L180) | Derive a package identity even for a standalone module. |
| [D322](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-doc.md#L188) | Match emphasis boundaries consistently across both renderers. |
| [D323](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-doc.md#L205) | Render the site from the same JSON available to other tools. |
| [D324](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-doc.md#L208) | Include private items in generated documentation because links can refer to them. |
| [D325](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-doc.md#L210) | Escape syntax outside the supported Markdown subset. |
| [D326](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-doc.md#L212) | Give members predictable anchors on their type page. |
| [D327](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-doc.md#L215) | Resolve filename collisions even on case-insensitive file systems. |
| [D328](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-doc.md#L218) | Take package metadata from the entry in the source plan. |
| [D331](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-doc.md#L252) | Scope checks for standard modules to the entry package. |
| [D332](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-doc.md#L249) | Use source location to distinguish standard library units. |
| [D334](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-doc.md#L233) | Compare Markdown implementations on reproducible generated examples. |
| [D335](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-doc.md#L238) | Disambiguate item anchors and headings sharing a name. |
| [D337](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/gate-speed-t1.md#L217) | Monitor host load during measurement so mid-run contention is visible. |
| [D339](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L372) | Offer module names inside module declarations. |
| [D340](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L377) | Recognize the declaration only in the first significant token position. |
| [D341](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L381) | Prepare editor results during idle time for the active document. |
| [D342](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L388) | Redirect idle work when the active document closes. |
| [D343](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L393) | Let tests exercise the semantic token limit with smaller files. |
| [D344](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L395) | Send diagnostic description links only to supporting clients. |
| [D345](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L399) | Prioritize document analysis over optional background work. |
| [D346](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L403) | Reject rename targets that collide with built-in types. |
| [D347](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-doc.md#L241) | Check documentation on the open document as it changes. |
| [D348](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-doc.md#L245) | Link documentation warnings to the same help as errors. |
| [D349](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-doc.md#L201) | Match Python's treatment of nonprintable characters in Markdown error messages. |
| [D350](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-doc.md#L199) | Make heading anchors unique across the complete page. |
| [D351](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-doc.md#L196) | Use an ASCII case fold for predictable page filenames. |
| [D352](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-doc.md#L194) | Reset heading counters at each page boundary. |
| [D353](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-doc.md#L192) | Use severity to select help where diagnostic spans overlap. |
| [D355](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L407) | Fall back to unversioned file edits for older clients. |
| [D356](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L410) | Remove comments belonging only to an unreachable match arm. |
| [D357](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L412) | Invalidate cached manual links on relevant file changes. |
| [D358](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L415) | Exclude strings and comments when discovering runnable functions. |
| [D359](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L417) | Limit comment deletion to the indentation of the removed arm. |
| [D360](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L419) | Restrict chapter invalidation to the diagnostics chapter. |
| [D361](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L421) | Treat a mismatched module path separately during standalone analysis. |
| [D362](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L425) | Omit the receiver hint only when method syntax supplies the receiver. |
| [D363](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L427) | Avoid a persistent manual cache without file notifications. |
| [D364](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L429) | Check path components when recognizing a chapter update. |
| [D365](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L431) | Distinguish files outside package source roots even under a manifest. |
| [D366](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L434) | Cache help briefly without watchers to handle repeated hover requests. |
| [D367](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L436) | Reuse a hint index for requests against the same analysis. |
| [D368](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L439) | Count every truncated response but avoid repeated notices. |
| [D369](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L441) | Include namespace prefixes and receivers in semantic tokens. |
| [D372](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L449) | Match a complete import keyword before scanning module prefixes. |
| [D374](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L454) | Avoid counting unrelated same-spelling references as rename collisions. |
| [D375](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L458) | Preserve usable hints by function while an edit is incomplete. |
| [D377](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L469) | Offer to convert a misplaced documentation comment to ordinary text. |
| [D380](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/docs-consolidation.md#L122) | Allow planned document names in the roadmap and verify actual links. |
| [D384](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/docs-consolidation.md#L128) | Preserve names in historical state notes after moving their source documents. |

## Borrow engine refinements

| Record | Decision and rationale |
| --- | --- |
| [D401](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L186) | Account for implicitly borrowed roots in the addressed set. |
| [D403](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L194) | Give the fallback engine a fresh budget when the address approximation fails. |
| [D404](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L198) | Skip holders outside the live set when pruning sparse state. |
| [D406](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L207) | Introduce region handles before changing the join algorithm to isolate differences. |
| [D407](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L210) | Keep loans directly available in regions that need no merge variables. |
| [D408](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L216) | Cache materialized loan sets until the region table changes. |
| [D409](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L223) | Distinguish an analysis cost change from an ownership rule change. |
| [D410](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L232) | Run the reference engine first so both analyses share comparable loan identities. |
| [D411](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L249) | Collect all predecessors before computing a join to avoid repeated set growth. |
| [D412](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L264) | Avoid changing traversal state while inspecting an existing region. |
| [D414](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L278) | Cache holder permissions until the underlying region changes. |
| [D416](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L294) | Build a reverse index to find the holders affected by a region change. |
| [D419](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L312) | Include indirectly reachable pointees when estimating a step's effects. |
| [D420](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L319) | Measure sparse pools and regions in the same run. |
| [D421](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L324) | Compare sparse table sizes against a measured dense baseline. |
| [D422](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L328) | Share loop region storage only when control flow and definitions permit it. |
| [D423](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L336) | Preserve equivalent leaves instead of rebuilding them at merges. |
| [D424](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L340) | Select an engine explicitly in tests for repeatable comparisons. |
| [D425](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L346) | Keep dense scan limits to catch regressions in the reference engine. |
| [D427](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L356) | Track the loan behind a byte view of text. |
| [D428](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L363) | Include breaks, deferred execution and deep scopes in scaling tests. |
| [D429](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L367) | Base static text lifetime on the operand's origin. |
| [D430](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L376) | Preserve the literal origin of an immutable text binding. |
| [D431](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L392) | Limit work charged by an unsuccessful analysis attempt. |
| [D432](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L397) | Use one strongly connected component traversal to fold region cycles. |
| [D433](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L400) | Separate loan liveness bookkeeping from its consumers. |
| [D441](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L387) | Revisit work limits when larger valid programs exceed the earlier measured slope. |
| [D442](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L403) | Test repeated pointer reassignment as a separate scaling workload. |
| [D443](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L407) | Distinguish growth in stored set nodes from work done in the region fold. |
| [D444](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L411) | Measure nested loops at multiple sizes to bound CPU growth. |
| [D445](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L415) | Raise the per-byte allowance to fit measured valid sparse workloads. |
| [D446](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L420) | Require the small nested loop case to fit the new default. |
| [D447](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L424) | Retain a refusal case combining many deferred actions and joins. |
| [D448](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L427) | Bound prefix set storage using its measured logarithmic factor. |
| [D449](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L430) | Cap absolute work so a large input cannot indefinitely increase its own allowance. |
| [D452](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L445) | Use the dense engine on small functions where sparse bookkeeping costs more. |

## Generic instances and interfaces

| Record | Decision and rationale |
| --- | --- |
| [D455](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L210) | Resolve receiver methods through a declared interface requirement. |
| [D456](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L215) | Delay generic calls until both inference and explicit arguments can be checked. |
| [D458](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L221) | Recognize built-in marker bounds before looking up ordinary interfaces. |
| [D459](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L227) | Apply explicit arguments before using the expected result to infer missing types. |
| [D460](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L232) | Check bounds against established conformances or a caller's own bounds so method errors stay at the implementation. |
| [D461](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L236) | Separate signature checking from instance generation in builds. |
| [D462](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L239) | Invalidate consuming code when the generic definition's source changes. |
| [D465](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L250) | Use concrete cleanup information when lowering an instance. |
| [D466](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L253) | Recheck instances in tests to verify the generic body's guarantees. |
| [D467](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L257) | Resolve bound calls to the implementing enum or primitive method. |
| [D468](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L259) | Give generic methods the same checking model as generic free functions. |
| [D471](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L270) | Assign each concrete generic record or enum a distinct nominal type. |
| [D472](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L276) | Obtain type arguments directly from literal and variant paths. |
| [D473](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L280) | Represent partially instantiated types symbolically during checking. |
| [D474](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L289) | Validate an alias target once against its parameters. |
| [D475](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L295) | Keep an associated type opaque until its implementation is known. |
| [D476](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L302) | Make the owner's type parameters available to its methods. |
| [D477](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L308) | Resolve aliases in constructors and variant paths to the underlying type. |
| [D478](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L311) | Resolve declared bounds before interpreting fields or signatures. |
| [D479](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L317) | Apply implementations to the generic template so they cover instances consistently. |
| [D480](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L325) | Attach a destructor to the generic record template. |
| [D481](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L332) | Bound nesting to prevent runaway instance construction. |
| [D482](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L337) | Interpret Self in a generic body as the corresponding parameterized owner. |
| [D483](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L341) | Dispatch static calls through the target of a generic alias. |
| [D484](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L344) | Allow integer constant parameters to contribute to instance identity. |
| [D485](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L350) | Infer omitted arguments from the contents of a generic literal or variant. |
| [D486](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L354) | Allow enum destructors to own cleanup for the active variant. |

## Debugging and runtime tools

| Record | Decision and rationale |
| --- | --- |
| [D500](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L149) | Account for the limits of debugger wildcard matching when displaying payloads. |
| [D501](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L155) | Give optional values a recognizable generic name in debug output. |
| [D505](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L167) | Reject debug generation options during a check that emits no code. |
| [D506](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L169) | Disable debug generation explicitly when comparing existing performance baselines. |
| [D507](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L173) | Document why Windows debug output can differ between rebuilds. |
| [D508](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L181) | Stage sanitizer support so the tool can report unavailable combinations. |
| [D509](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L185) | Select address instrumentation at build time. |
| [D510](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L189) | Place the Windows sanitizer runtime beside the program so the loader finds it. |
| [D511](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L193) | Put the test fault inside instrumented allocation code. |
| [D512](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L197) | Link the Linux address sanitizer runtime statically. |
| [D513](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L204) | Show the instrumented IR when checking address-sanitized output. |
| [D514](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L207) | Set default runtime options explicitly on non-Windows systems. |
| [D515](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L215) | Let the project driver select sanitizers for each profile. |
| [D516](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L221) | Require a root function with the expected byte-slice signature as the fuzz target. |
| [D517](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L229) | Handle the target machine's ELF constructor representation for runtime initialization. |
| [D518](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L236) | Preserve a separate argument channel for the fuzzing runtime. |
| [D519](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L249) | Include the build identity in panic traces to identify the right image. |
| [D520](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L254) | Invoke the symbolizer only for output containing frame records. |
| [D521](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L258) | Identify symbols by the executable's build ID so traces can be matched to the right binary. |
| [D522](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L260) | Install a temporary interrupt handler in the fuzz driver so the child can still receive interrupts. |
| [D523](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L263) | Preserve source path remapping when linking Windows debug data. |
| [D524](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L267) | Bound symbolization work by limiting the number of frames. |
| [D525](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L271) | Verify that the trace and executable describe the same build. |
| [D526](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L276) | Require at least one file and line before treating a trace as resolved. |
| [D528](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L281) | Allow tests to exercise symbolizer failures with a stand-in program. |
| [D529](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L283) | Keep the timeout positive because zero would disable it. |
| [D531](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/int128.md#L58) | Archive optimized arithmetic helpers separately to support selective linking. |

## Text, patterns and interfaces

| Record | Decision and rationale |
| --- | --- |
| [D534](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r2-text.md#L83) | Keep character values distinct from numbers so arithmetic cannot create invalid scalars. |
| [D535](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r2-text.md#L85) | Convert a character through its scalar value before applying normal integer conversions. |
| [D539](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r2-text.md#L94) | Require exhaustive integer and character patterns when no catch-all arm is present. |
| [D540](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r2-text.md#L96) | Reject overlapping match patterns so lowering may test alternatives in any order. |
| [D541](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r2-text.md#L99) | Diagnose empty ranges separately from invalid half-open patterns. |
| [D542](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r2-text.md#L100) | Begin alternative patterns with literals and ranges before adding enum bindings. |
| [D543](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r2-text.md#L102) | Require a value when matching integer or character patterns without bindings. |
| [D544](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r2-text.md#L104) | Give literal `StringView` values a compiler-known name and the layout of a byte slice. Runtime views also need loans. |
| [D547](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r2-text.md#L113) | Recognize text byte access in the checker so byte length and indexing agree. |
| [D549](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r2-text.md#L119) | Ship standard modules as source to make them available to the ordinary loader. |
| [D554](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r2-text.md#L134) | Diagnose local modules that conflict with standard library imports. |
| [D555](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r2-text.md#L137) | Apply borrowing restrictions to text views so their backing storage stays live. |
| [D556](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r2-text.md#L142) | Mark both unsafe declarations and explicit unsafe regions. |
| [D557](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r2-text.md#L150) | Record limitations of tracking loans through text values in the initial implementation. |
| [D558](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r2-text.md#L159) | Restrict mutable access to values containing views until stored loans can be modeled. |
| [D559](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L359) | Distinguish type and constant arguments during parsing. |
| [D560](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L364) | Check interpolation structure before parsing the embedded expression. |
| [D561](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r2-text.md#L164) | Normalize raw literal line endings to keep values portable. |
| [D562](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r2-text.md#L168) | Separate invalid runtime concatenation from interpolation awaiting implementation. |
| [D566](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L373) | Reject duplicate method names across implementations and inherent declarations. |
| [D567](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L376) | Include interfaces and implementations in published module metadata. |
| [D568](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L378) | Reserve a distinct range of diagnostics for documentation checks. |
| [D569](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L384) | Scope method availability for implementations declared outside the target's module. |
| [D570](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L387) | Support implementations on enums and primitive scalar types. |
| [D571](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L393) | Start interface parameters with unbounded types. |

## Memory access

| Record | Decision and rationale |
| --- | --- |
| [D572](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L234) | Treat pointers from foreign code according to their external provenance. |
| [D573](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L238) | Expose raw slice construction through explicitly unsafe operations. |
| [D574](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L242) | Define how raw views acquire a lifetime without explicit lifetime parameters. |
| [D575](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L246) | Use a compiler-checked marker for types suitable for plain byte operations. |
| [D576](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L248) | Build extension chains using existing raw-address operations. |
| [D578](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L251) | Exercise foreign-call shapes with native test functions before C support is available. |
| [D579](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L253) | Check that storage is still available before forming a raw address. |
| [D580](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L255) | Lower address extraction with the LLVM operation that preserves pointer provenance rules. |
| [D581](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L257) | Key cached builds by the chosen runtime checks. |
| [D582](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L258) | Avoid promising LLVM more than the raw pointer contract guarantees. |
| [D584](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L261) | Prevent explicit forgetting from bypassing mandatory linear cleanup. |
| [D585](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L263) | Keep raw access subject to the lifetime of conflicting live borrows. |
| [D586](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L265) | Make changes to pointer mutability explicit. |
| [D587](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L267) | Extend runtime alignment checks to volatile operations. |
| [D588](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L270) | Preserve the non-null invariant of pointers constructed by safe code. |
| [D589](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L274) | Require explicit care when writing linear values to uninitialized storage. |
| [D590](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L276) | Define zero distance for zero-sized elements to avoid division by zero. |
| [D591](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L278) | Restrict cast target syntax to avoid implicit pointer construction. |
| [D593](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L400) | Use a dedicated diagnostic for unsatisfied interface bounds. |
| [D595](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L283) | Recognize raw address syntax contextually so existing identifiers remain available. |

## Interpolation and language ergonomics

| Record | Decision and rationale |
| --- | --- |
| [D600](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/string-format.md#L36) | Require a formatting target for runtime interpolation so a bare expression cannot allocate silently. |
| [D601](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/string-format.md#L39) | Fold constant text additions so the result can use static storage. |
| [D602](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/string-format.md#L42) | Keep formatting independent of the machine's locale. |
| [D603](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/string-format.md#L43) | Start with built-in formattable types while establishing the handler contract. |
| [D604](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/string-format.md#L17) | Split interpolation syntax only at the outer level to preserve nested expressions. |
| [D605](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/string-format.md#L21) | Measure text alignment in Unicode scalars. |
| [D607](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/string-format.md#L46) | Fold constant text holes when no formatting operation remains. |
| [D608](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/string-format.md#L56) | Evaluate each hole once in order even if output space runs out. |
| [D610](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/string-format.md#L65) | Restrict handlers to recognized standard destinations. |
| [D611](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/string-format.md#L71) | Use a small shared set of numeric format specifiers. |
| [D612](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/string-format.md#L77) | Keep boolean and character output consistent with source notation. |
| [D614](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/string-format.md#L80) | Check constant format strings against the value type at compile time. |
| [D615](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/variadics.md#L26) | Use a homogeneous slice as the representation of variadic arguments. |
| [D616](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/variadics.md#L29) | Reuse an existing slice when passed explicitly. |
| [D617](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/variadics.md#L34) | Pass an empty slice without allocating an array for zero arguments. |
| [D618](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/variadics.md#L35) | Refuse mutable variadic slices because mutations to the caller's temporary array would be lost. |
| [D619](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/variadics.md#L37) | Apply ordinary element conversion and borrowing to each variadic argument. |
| [D620](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/variadics.md#L42) | Keep variadic dispatch unambiguous by relying on the absence of overloading. |
| [D627](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/core-ergonomics.md#L8) | Match the parenthesized syntax of existing loops for collection iteration. |
| [D628](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/core-ergonomics.md#L12) | Distinguish half-open ranges from inclusive endpoints. |
| [D629](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/core-ergonomics.md#L14) | Use indexing or `last()` for the final element to avoid another indexing syntax. |
| [D630](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/core-ergonomics.md#L15) | Bind array and slice elements by reference to avoid copies. |
| [D631](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/core-ergonomics.md#L18) | Use direct iteration over built-in collections where indexing suffices. |
| [D632](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/core-ergonomics.md#L22) | Share slice notation across arrays, views and text. |
| [D633](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/core-ergonomics.md#L29) | Use element position for tuple identity so field names can serve as documentation. |
| [D634](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/core-ergonomics.md#L35) | Use ordinary tuples for multiple results so failure handling still composes. |
| [D635](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/core-ergonomics.md#L36) | Allow destructuring to extract only selected components. |
| [D637](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/core-ergonomics.md#L45) | Keep named tests alongside the code they exercise. |
| [D638](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/core-ergonomics.md#L48) | Retain assertion checks in all build profiles. |
| [D639](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/core-ergonomics.md#L51) | Isolate tests in processes so a panic cannot terminate the runner. |
| [D640](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/core-ergonomics.md#L54) | State the expected panic in the test declaration. |
| [D641](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/core-ergonomics.md#L58) | Expose embedded bytes as a read-only static slice without allocation. |
| [D642](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/core-ergonomics.md#L60) | Resolve embedded files relative to their source and enforce the package boundary. |
| [D643](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/core-ergonomics.md#L67) | Label loops so a nested exit can name the intended target. |
| [D648](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/core-ergonomics.md#L86) | Supply default interface bodies for methods shared by multiple implementations. |
| [D649](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/core-ergonomics.md#L94) | Keep guarded arms out of unconditional coverage checks. |
| [D650](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/core-ergonomics.md#L96) | Combine alternatives with inclusive ranges in patterns. |
| [D652](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/core-ergonomics.md#L105) | Represent generators as an anonymous iterator. |

## Raw storage and layout

| Record | Decision and rationale |
| --- | --- |
| [D653](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L306) | Require an element size before permitting pointer arithmetic. |
| [D659](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L322) | Preserve mandatory cleanup for values that can contain a linear parameter. |
| [D660](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L326) | Limit unanchored raw views to the enclosing scope. |
| [D661](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L331) | Parse a parenthesized operand after the raw address operator consistently. |
| [D662](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L333) | Distinguish loans formed through raw pointers from ordinary local borrows. |
| [D663](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L337) | Support typed pointer reads and writes for sized objects. |
| [D664](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L343) | Run memory fault cases under the host address sanitizer. |
| [D665](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L347) | Restrict raw reads of values carrying loans because the checker needs their origins. |
| [D666](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L353) | Use target allocation size and ABI alignment for layout queries. |
| [D667](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L361) | Treat reads through a raw dereference consistently with pointer methods. |
| [D668](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L367) | Share one mapping from checked types to IR layout. |
| [D669](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L371) | Resolve field offsets through named fields so the result is a compile-time constant. |
| [D670](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L376) | Reserve static assertions to prevent ordinary functions from shadowing them. |
| [D671](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L379) | Delay layout-dependent constants until the relevant types have resolved. |
| [D672](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L384) | Define which types may be handled as plain bytes. |
| [D673](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L389) | Recompute plain-data eligibility from the module's published layout. |
| [D674](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L392) | Require concrete layout evidence for bitwise conversion. |
| [D675](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L395) | Share lowering with existing pointer operations for byte-level access. |
| [D676](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L400) | Report violations of the inferred `Plain` contract for both unsatisfied bounds and user implementations. |
| [D677](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L402) | Permit copying values satisfying the plain-data bound. |
| [D678](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L404) | Allow the construction keyword in member position for library constructors. |
| [D679](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L407) | Take a mutable receiver when reading initialized storage to avoid moving its container. |
| [D680](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L412) | Define uninitialized storage as a standard generic type with private representation. |
| [D684](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L426) | Map address zero to absence when constructing an optional pointer. |
| [D685](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L428) | Reject a null backing address when constructing raw slices. |
| [D686](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L431) | Check pointer offsets for representable byte counts before arithmetic. |
| [D687](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L436) | Expose unchecked UTF-8 conversion through an explicit unsafe function. |
| [D688](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L443) | Bound byte counts during memory copy and fill operations. |
| [D689](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L447) | Apply module instrumentation consistently to generated functions. |
| [D690](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L451) | Retain ordering constraints when another module refers to a layout-dependent constant. |
| [D691](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L456) | Define plain-data requirements for upcoming type forms. |
| [D692](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/layout-control.md#L296) | Check directive names and placement against a registry at parse time. |
| [D693](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/layout-control.md#L301) | Include effective directives in metadata used to detect interface changes. |
| [D695](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/layout-control.md#L308) | Separate recognized directives from those with implemented semantics. |
| [D696](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/layout-control.md#L313) | Introduce the layout engine and alignment queries together to keep their answers consistent. |
| [D698](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/layout-control.md#L324) | Preserve explicit field alignment in generated layouts. |
| [D699](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/layout-control.md#L330) | Limit C records to types whose representation is defined at the boundary. |

## Layout and interface decisions with shared numbers

Two design records assigned the same numbers in this interval. Each entry
links to the decision for the stated topic.

| Record | Decision and rationale |
| --- | --- |
| [D700](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/interface-syntax-revert.md#L156) (interface) | Require the defining module to own part of a conformance. |
| [D700](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/layout-control.md#L336) (layout) | Separate field layout and interoperation tests into a bounded delivery step. |
| [D701](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/interface-syntax-revert.md#L157) (interface) | Use qualification to select an implementation when a call is ambiguous. |
| [D701](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/layout-control.md#L339) (layout) | Represent C union members as overlapping storage. |
| [D702](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/interface-syntax-revert.md#L158) (interface) | Keep local conformances on the type declaration to prevent duplicate spellings. |
| [D702](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/layout-control.md#L346) (layout) | Fold named directive constants before field resolution so they obey literal limits. |
| [D703](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/interface-syntax-revert.md#L158) (interface) | Restrict unsafe assertions to the markers covered by the original contract. |
| [D703](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/layout-control.md#L349) (layout) | Emit sorted layout data for comparison with external tools. |
| [D704](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/interface-syntax-revert.md#L159) (interface) | D709 supersedes this spelling and reserves the colon after a C enum name for its representation. |
| [D704](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/layout-control.md#L352) (layout) | Test native union examples independently of mixed-language execution. |
| [D705](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/interface-syntax-revert.md#L159) (interface) | Defer conditional implementations until the syntax can express their bounds. |
| [D705](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/layout-control.md#L354) (layout) | Reuse the underlying IR type while keeping a distinct source identity. |
| [D706](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/interface-syntax-revert.md#L160) (interface) | Retire `E0411` and preserve the other conformance codes to avoid renumbering documentation errors. |
| [D706](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/layout-control.md#L357) (layout) | Begin distinct types with copyable representations and built-in equality until ownership conversions are supported. |
| [D707](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/interface-syntax-revert.md#L162) (interface) | Reject a primitive method lacking a corresponding implementation. |
| [D707](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/layout-control.md#L359) (layout) | Preserve the distinct type's own name in the debugger. |
| [D708](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/interface-syntax-revert.md#L163) (interface) | Introduce an explicit keyword for standalone conformances. |
| [D708](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/layout-control.md#L361) (layout) | Use storage with capped alignment for over-aligned fields in packed records. |
| [D709](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/interface-syntax-revert.md#L165) (interface) | Use the same implementation keyword on declarations and standalone statements. |
| [D709](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/layout-control.md#L367) (layout) | Pass packed records indirectly and refuse references that require stronger alignment. |

## Conformance resolution

| Record | Decision and rationale |
| --- | --- |
| [D710](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/interface-syntax-revert.md#L168) | Restrict statement targets to type names and let associated definitions inherit visibility from the conformance. |
| [D712](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/interface-syntax-revert.md#L185) | Provide the replacement spelling for obsolete interface syntax. |
| [D715](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/interface-syntax-revert.md#L190) | Reuse conformance checking for the new statement syntax. |
| [D719](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/interface-syntax-revert.md#L204) | Keep the owner visible in the internal identity of a qualified method. |
| [D720](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/interface-syntax-revert.md#L209) | Resolve an explicitly qualified call using its written interface spelling. |
| [D721](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/interface-syntax-revert.md#L213) | Check qualified methods against the corresponding conformance statement. |
| [D722](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/interface-syntax-revert.md#L219) | Resolve associated types through the selected qualified implementation. |
| [D723](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/interface-syntax-revert.md#L224) | Avoid a collision between implementation and documentation error codes. |
| [D724](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/interface-syntax-revert.md#L228) | Preserve each conformance statement as a distinct checker record. |
| [D725](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/interface-syntax-revert.md#L234) | Refuse specialization on a single instance until its interaction with general rules is defined. |
| [D726](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/interface-syntax-revert.md#L241) | Fall back to resolved type identity for equivalent alias spellings. |
| [D727](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/interface-syntax-revert.md#L251) | Use one spelling for qualified members of generic owners. |
| [D732](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L426) | Verify equality support wherever ordering relies on it. |
| [D733](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L429) | Import and alias interfaces through the standard symbol mechanism. |
| [D735](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L434) | Recognize built-in scalar operations when satisfying standard operator bounds. |
| [D736](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L440) | Use an associated output type so indexing can return different element types. |
| [D737](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L447) | Carry interface arguments through bounds and apply defaults where omitted. |
| [D738](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L455) | Use the selected operator method to guide operand inference. |
| [D740](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L464) | Preserve associated types when a generic operator is resolved via a bound. |
| [D741](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L472) | Determine which methods can dispatch through an interface object individually. |

## Closures and borrowed values

| Record | Decision and rationale |
| --- | --- |
| [D743](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L482) | Require grouping to distinguish a compound pointer type from its function result. |
| [D745](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L495) | Model both levels of borrowing when a reference points to a borrowed record. |
| [D746](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L503) | Treat captures as fields of an anonymous borrowed record. |
| [D747](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L514) | Scope callable bounds to the parameters that receive them. |
| [D748](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L520) | Represent a borrowed callable with an environment reference and dispatch table. |
| [D749](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L527) | Reborrow mutable captures according to how the closure uses them. |
| [D750](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L534) | Propagate outer captures through intervening closure environments. |
| [D751](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L540) | Make explicit ownership transfer visible in the capture list. |
| [D752](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L550) | Accept closures that can satisfy a single consuming call. |
| [D753](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L557) | Store an owned callable's environment and dispatch information together. |
| [D754](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L568) | Adapt references to native function pointers for borrowed callable parameters. |
| [D755](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L576) | Parameterize a nested closure by the surrounding generic context. |
| [D756](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L585) | Consume the environment exactly once on an owned one-shot call. |
| [D757](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L596) | Allow earlier parameters in later bounds to express dependencies. |
| [D758](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L285) | Compare stored loans at each field position to protect borrowed storage. |
| [D759](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L288) | Require recognizable move-and-restore forms so the checker can prove restoration. |
| [D760](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L292) | Represent an unknown borrowed argument with a conservative loan. |
| [D761](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L296) | Diagnose borrowed associated types that exceed the declared contract. |
| [D762](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L304) | Define error precedence when an inferred argument violates more than one bound. |
| [D763](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L306) | Treat destructor execution as a use in liveness analysis. |
| [D764](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L312) | Match destructor liveness to lexical cleanup scopes. |
| [D765](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L318) | Analyze references carrying loans beyond the first level. |
| [D766](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L325) | Admit borrowed callable environments through callable bounds. |
| [D767](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L331) | Preserve inner loans when borrowing a reference field through a parameter. |
| [D768](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L336) | Require all loans to end before moving a value. |
| [D769](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L341) | Track every possible referent of a local holding a nested reference. |
| [D770](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L349) | Tie a returned associated view to the source field named by the requirement. |
| [D771](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L357) | Return named parts from slice splitting so callers can retain separate views. |
| [D772](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L362) | Use a verified split boundary to justify independent writable halves. |
| [D774](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L810) | Match the split rule against the declared field shape. |
| [D775](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L604) | Require a replacement value to preserve the destination's borrow contract. |
| [D776](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L609) | Carry backing-storage loans through text views. |
| [D777](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-fmt-s1.md#L253) | Account for both text and separator lifetimes in split iteration. |
| [D778](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L619) | Put text operations on the standard view type to give methods a single owner. |
| [D779](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L633) | Suggest the missing standard module when a view method is unavailable. |
| [D780](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L374) | Isolate the text view in a small leaf module so literals avoid importing collections. |
| [D781](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L386) | Avoid a name collision between the storage field and the byte accessor. |
| [D782](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L391) | Preserve the declared names of standard modules across package builds. |
| [D785](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L398) | Reuse the leaf-module model for C and wide strings. |
| [D786](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L426) | Keep static borrowed records subject to storage restrictions. |
| [D787](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L409) | Inline simple field projections to avoid accessor overhead. |
| [D788](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L417) | Restrict projection inlining across module boundaries. |
| [D790](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L831) | Identify generated bindings from their file banner. |
| [D791](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L888) | Include local headers in the lock digest to detect changes to binding inputs. |
| [D792](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L894) | Vendor bindings as a complete module root. |
| [D793](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L897) | Permit project-defined environment names for locating header roots. |
| [D794](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L899) | Bound header parsing by wall time because the underlying parse cannot be interrupted reliably. |
| [D795](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L901) | Make compiler include discovery optional across different libclang installations. |

## Records, allocation and collections

| Record | Decision and rationale |
| --- | --- |
| [D814](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/layout-control.md#L385) | Match the target ABI when packed bitfields cross storage units. |
| [D815](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/layout-control.md#L389) | Account for explicit padding in GPU record layout. |
| [D817](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r5-alloc-collections.md#L193) | Store the original pointer for Windows allocations requiring extra alignment. |
| [D819](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r5-alloc-collections.md#L198) | Distinguish invalid layouts from allocation failure through a common error type. |
| [D823](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r5-alloc-collections.md#L207) | Separate low-level allocation operations from the allocator interface. |
| [D824](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r5-alloc-collections.md#L211) | Require a receiving parameter to admit linear values explicitly. |
| [D827](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r5-alloc-collections.md#L220) | Express safe bulk copies through standard slice functions. |
| [D828](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L600) | Keep release metadata after the dispatch slots so requirement indices stay stable. |
| [D829](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r5-alloc-collections.md#L226) | Keep `AllocRef` in a leaf module to avoid an import cycle. D834 supersedes the public path with `std::memory::AllocRef`. |
| [D830](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r5-alloc-collections.md#L235) | Specify the failure behavior of infallible list growth. |
| [D831](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r5-alloc-collections.md#L239) | Provide borrowed list views without transferring the elements. |
| [D833](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r5-alloc-collections.md#L248) | Include the defining unit in cache dependencies to track relevant changes. |
| [D834](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r5-alloc-collections.md#L256) | Re-export memory facilities through a common public module. |
| [D835](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r5-alloc-collections.md#L265) | Compare lists through a function requiring equality on their elements. |
| [D836](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r5-alloc-collections.md#L290) | Default the equality operand to the implementing type while allowing other types. |
| [D838](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r5-alloc-collections.md#L283) | Grant fresh loans only to recognized arena operations. |
| [D839](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r5-alloc-collections.md#L298) | Allocate arena storage lazily and amortize later growth. |
| [D840](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r5-alloc-collections.md#L304) | Require allocator implementations to uphold the layout guarantees that safe containers rely on. |
| [D842](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r5-alloc-collections.md#L323) | Preserve the buffer's original contents when formatting overflows. |
| [D843](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L232) | Expose the number of bytes written so callers can handle partial writes. |
| [D844](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L237) | Keep the host's default handling of writes to closed pipes. |
| [D845](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L244) | Define replacement behavior for malformed text sent to the Windows console. |
| [D846](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L248) | Return an optional native string so missing environment values stay distinct from errors. |
| [D847](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L257) | Create the temporary file beside the target for atomic replacement. |
| [D848](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L265) | Keep paths as borrowed bytes so they can represent non-Unicode names. |
| [D849](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L273) | Normalize the platform-specific prefix when reporting canonical paths. |
| [D850](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L331) | Allow printing to report output failures. |
| [D851](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L321) | Define how a fallible entry point reports an error. |
| [D852](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/concurrency.md#L82) | Protect shared output storage with a reentrant lock. |
| [D854](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L293) | Reject inputs that the operating system would interpret differently. |

## Concurrency

| Record | Decision and rationale |
| --- | --- |
| [D856](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/memory-model.md#L153) | Compute thread capabilities when requested to handle conditional implementations. |
| [D857](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/memory-model.md#L159) | Lower recognized atomic operations through the compiler's pointer operation representation. |
| [D858](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/memory-model.md#L165) | Match conditional marker parameters to the owner's declared parameter list. |
| [D859](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/memory-model.md#L171) | Preserve conditional thread support for collections as their element types permit. |
| [D860](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/memory-model.md#L175) | Treat allocator references as thread-bound when the allocator's guarantees are unknown. |
| [D861](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/concurrency.md#L172) | Combine callable and transfer bounds for work handed to another thread. |
| [D862](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/concurrency.md#L175) | Name the thread entry operation to avoid the reserved asynchronous keyword. |
| [D865](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/memory-model.md#L185) | Provide the lock-free query on supported atomic representations. |
| [D867](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/memory-model.md#L192) | Expose fence operations through the standard atomic module. |
| [D868](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/concurrency.md#L184) | Serialize panics after the thread library is active. |
| [D869](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/concurrency.md#L192) | Propagate a linear obligation only when the corresponding argument requires it. |
| [D870](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/concurrency.md#L202) | Reuse the ordinary join handle for scoped work. |
| [D871](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/concurrency.md#L206) | Restrict scoped thread loans to captures and globals because helper signatures cannot express the scope lifetime. |
| [D872](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/concurrency.md#L211) | Retain scoped captures to the end of the enclosing body to detect repeated mutable borrows in a loop. |
| [D873](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/concurrency.md#L215) | Track active tasks so a scope cannot end while a worker is running. |
| [D874](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/concurrency.md#L219) | Borrow a mutable guard across condition waits to preserve lock ownership. |
| [D875](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/concurrency.md#L223) | Use Darwin's existing wait primitives to avoid raising the minimum macOS version. |
| [D876](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/concurrency.md#L226) | Include the Windows synchronization dependency with the code that needs it. |
| [D877](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/concurrency.md#L229) | Define the timeout operation in terms of one bounded wait. |
| [D878](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/concurrency.md#L233) | Allow composite constant initializers before general constant functions. |
| [D879](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/concurrency.md#L238) | Select thread-local access according to the target's executable format. |
| [D880](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/concurrency.md#L242) | Track the current output lock owner for recursive acquisition. |
| [D881](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/concurrency.md#L252) | Establish the main thread explicitly for test executables. |
| [D882](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/concurrency.md#L256) | Return both channel endpoints through a single value. |
| [D883](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/concurrency.md#L265) | Build thread-sanitized runtime variants to include synchronization in instrumentation. |
| [D884](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/concurrency.md#L270) | Disable identical code folding when instrumented functions need separate identities. |
| [D885](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/concurrency.md#L274) | Wake a waiting sender only after a receive has made space available. |
| [D889](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/memory-model.md#L211) | Represent optional pointers in one word using a null address for absence. |
| [D890](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/memory-model.md#L219) | Preserve C pointer nullability when generating field types. |
| [D891](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L187) | Wrap a waitable operating-system resource in an owning handle. |
| [D892](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L192) | Round timeouts up to the operating system's resolution and treat readiness as a signal even on hang-up. |
| [D893](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L197) | Distinguish signaling from timeout with a dedicated result type. |

## Vectors and numerical operations

| Record | Decision and rationale |
| --- | --- |
| [D897](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L179) | Interpret a mask lane through its sign bit for consistent selection and reduction. |
| [D898](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L181) | Match signed mask lanes to the size of the input lanes. |
| [D899](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L182) | Use pinned toolchain descriptions to generate intrinsic tables reproducibly. |
| [D900](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L184) | Avoid double rounding in conversions to narrow floating-point formats. |
| [D901](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L187) | Reject vector lengths that have no corresponding GPU layout. |
| [D902](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L188) | Check the scalar types representable in each proposed shader layout. |
| [D903](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L189) | Use the target C ABI to determine vector alignment. |
| [D904](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L191) | Put byte-order constructors on the resulting type. |
| [D907](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L200) | Recognize the vector type independently of the chosen import spelling. |
| [D908](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L202) | Use receiver syntax for selecting and shuffling lanes. |
| [D909](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L205) | Record the original broadcast restriction and its subsequent reversal. |
| [D911](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/hx1-hardening.md#L242) | Document limits of checking raw writes of values with callable bounds. |
| [D919](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L207) | Support cross-target compilation by emitting separate objects without a final link. |
| [D920](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L212) | Include required mathematical operations in the runtime archive. |
| [D921](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L216) | Return sine and cosine as a tuple once tuple support is available. |
| [D922](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L217) | Record the change to reject reversed or unordered clamp limits. |
| [D923](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L219) | Record the choice of a correctly rounded math implementation. |
| [D924](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L222) | Generate an independent set of math reference values for comparisons. |
| [D928](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L236) | Broadcast scalar operands explicitly in the checked vector expression. |
| [D930](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L245) | Pin the selected mathematical implementations for repeatable builds. |
| [D931](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L253) | Supply rounding and fused arithmetic where instructions would otherwise require external helpers. |
| [D932](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L263) | Reject constant clamp limits that would always cause a panic. |

## Standard library and generic contracts

| Record | Decision and rationale |
| --- | --- |
| [D933](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L282) | Give path constructors explicit conventions for interpreting text. |
| [D935](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/std-organization.md#L279) | Allow integer widening when the conversion preserves the value. |
| [D936](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/std-organization.md#L280) | Name byte access explicitly to distinguish bytes from characters. |
| [D938](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/std-organization.md#L157) | Share a view operation across types representing text. |
| [D939](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/std-organization.md#L283) | Enforce library-internal visibility through the language. |
| [D940](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/std-organization.md#L284) | Keep public import paths stable when splitting implementation modules. |
| [D945](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/std-organization.md#L133) | Document helpers shared across implementation modules as internal. |
| [D946](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L4) | Use the type parameter as qualifier for requirements without receivers. |
| [D947](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L5) | Reject type parameters that would hide a visible module alias. |
| [D948](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L6) | Apply borrowed record restrictions to explicitly borrowed enums. |
| [D949](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L7) | Publish all possible return sources to preserve their combined loans. |
| [D950](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r5-alloc-collections.md#L165) | Erase allocator types so collections do not require one instance per allocator. |
| [D951](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r5-alloc-collections.md#L167) | Use a shared allocator receiver and explicit interior mutation for state. |
| [D952](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r5-alloc-collections.md#L168) | Make the heap the default while supporting explicit allocator selection. |
| [D954](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r5-alloc-collections.md#L171) | Grow geometrically and bound allocation size by representable offsets. |
| [D956](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r5-alloc-collections.md#L173) | Consume the byte list during UTF-8 conversion to avoid copying valid input. |
| [D957](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r5-alloc-collections.md#L174) | Use a global allocator to keep shared handles compact. |
| [D958](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r5-alloc-collections.md#L176) | Grant fresh arena loans through a reviewed set of standard operations. |
| [D959](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r5-alloc-collections.md#L178) | Refuse values requiring individual cleanup in an arena without a drop list. |
| [D961](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r5-alloc-collections.md#L180) | Assign each store a unique process identity to distinguish handles. |
| [D962](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r5-alloc-collections.md#L182) | Use a keyed map hash and document the temporary key policy before OS randomness. |
| [D963](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r5-alloc-collections.md#L184) | Start with scalar control groups in an open-addressed map. |

## Platforms and foreign interfaces

| Record | Decision and rationale |
| --- | --- |
| [D980](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L216) | Use native APIs so text handling follows the operating system. |
| [D981](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L218) | Preserve native argument bytes even when conversion to UTF-8 fails. |
| [D982](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L219) | Load process arguments only when required by the program. |
| [D984](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L223) | Load libclang only during binding generation. |
| [D985](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L224) | Restrict header dependencies to declared include locations. |
| [D986](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L227) | Promise atomic replacement separately from durability after a power loss. |
| [D988](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L229) | List system dependencies in target configuration. |

## Validation and stored loans

| Record | Decision and rationale |
| --- | --- |
| [D1000](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/hx1-hardening.md#L225) | Keep carried loans live when using a value can still reach them. |
| [D1001](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/hx1-hardening.md#L230) | Attach split views beneath their anchor loans. |
| [D1002](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/hx1-hardening.md#L232) | Inject a reference mismatch to verify that cross-checks detect it. |
| [D1004](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L199) | Give panic analysis stable source names for reporting. |
| [D1005](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L202) | Enumerate panic sites explicitly to seed the call graph. |
| [D1006](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L205) | Define the analysis boundary for callees lacking a language body. |
| [D1007](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L207) | Treat indirect calls conservatively in the absence of target analysis. |
| [D1008](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L209) | Require a reason for each exception to the panic gate. |
| [D1009](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L212) | Run the optional panic analysis after ownership checking. |
| [D1010](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L2059) | Explain failed copy eligibility by naming the first failing component. |
| [D1011](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L2061) | Use member syntax to reference associated constants. |
| [D1012](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L2063) | Require explicit associated constants in each conformance. |
| [D1013](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L2065) | Limit associated type requirements to supported bound forms. |
| [D1014](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L2067) | Diagnose unsupported parameterized associated definitions at their declaration. |
| [D1015](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L2070) | Reject generic array lengths requiring unresolved associated constants. |
| [D1016](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L2072) | Avoid silently selecting between two same-named associated constants. |
| [D1018](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L563) | Restrict container loan storage to reviewed library operations. |
| [D1019](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L565) | Apply arena cleanup restrictions to elements retained by a list. |
| [D1020](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L567) | Use a FIFO arena list for frame execution order. D1034 later adds borrowed element access. |
| [D1021](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L569) | Keep closure storage in the caller so arena lists can borrow it. |
| [D1022](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L589) | Tie removed elements to the loans carried by the source list. |
| [D1023](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L601) | Infer a container store from the signature to avoid extra syntax. |
| [D1024](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L609) | Record stored loans at each possible borrow position in the caller. |
| [D1025](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L614) | Limit the callee's relaxation to eligible loans already present on entry. |
| [D1026](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L749) | Permit omitted defaults without requiring an extra literal marker. |
| [D1027](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L756) | Defer errors that depend on concrete instance layout until instantiation. |
| [D1028](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L773) | Track the source behind a chain of raw pointer operations. |
| [D1029](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L789) | Recognize static storage for literals and embedded data. |
| [D1030](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L800) | Keep a disabled module present with no active contents. |
| [D1031](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L644) | Reserve a projection component for loans carried through a reference. |
| [D1032](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L653) | Preserve nested loans when creating borrowed values in an arena. |
| [D1033](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L656) | Treat distinct fresh allocations as disjoint storage. |
| [D1034](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L660) | Support element access while retaining the list's stored loan information. |
| [D1036](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L706) | Track array element loans together when the index cannot be determined. |
| [D1037](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L717) | Keep both old and new loans when writing an array element because the checker does not distinguish indices. |
| [D1038](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L722) | Visit the index before the base to agree with element read order. |
| [D1039](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L737) | Reuse the array loan model for generic borrowed elements. |

## Reflection, constants and suspension

| Record | Decision and rationale |
| --- | --- |
| [D1045](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/rhift-language-needs.md#L94) | Keep flag sets in a library type with a narrow conversion rule. |
| [D1046](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/rhift-language-needs.md#L96) | Distinguish variant literals from runtime enum values when constructing flags. |
| [D1047](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/rhift-language-needs.md#L98) | Store flags in 32 bits to match the graphics APIs that consume them. |
| [D1048](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/rhift-language-needs.md#L100) | Expose raw flag bits so unknown C values can round-trip. |
| [D1049](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/rhift-language-needs.md#L102) | Use a process exit and marker to report skipped tests without unwinding. |
| [D1050](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/rhift-language-needs.md#L105) | Count skipped tests separately so continuous integration can report them without failing a run. |
| [D1051](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/rhift-language-needs.md#L107) | Preserve a conventional skip status outside the project test runner. |
| [D1052](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/rhift-language-needs.md#L108) | Emit reflection data only for requested types to control binary size. |
| [D1053](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/rhift-language-needs.md#L110) | Store descriptors as static text that library code can interpret. |
| [D1054](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/rhift-language-needs.md#L112) | Report incompatible field access without panicking. |
| [D1055](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/rhift-language-needs.md#L113) | Set both a step limit and a recursion limit for constant evaluation. |
| [D1057](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/async.md#L111) | Build explicit state machines to keep backend choices open and frame layout known. |
| [D1058](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/async.md#L113) | Place the proposed post-poll movement restriction in flow analysis. |
| [D1059](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/async.md#L114) | Pass reactor access through the task context so operations remain portable. |
| [D1060](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/async.md#L115) | Use an event-based Linux backend behind a replaceable interface. |
| [D1061](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/async.md#L116) | Begin with synchronous cleanup on cancellation. |
| [D1062](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/async.md#L117) | Permit wakes across threads while keeping the poll context local. |
| [D1063](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/async.md#L118) | Reuse suspension lowering for generators while omitting the waker that an iterator does not need. |
| [D1064](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/async.md#L119) | Keep executors optional so a program pays only for what it selects. |
| [D1065](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/rhift-language-needs.md#L115) | Recognize reflection syntax only where it introduces a supported declaration. |
| [D1066](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/rhift-language-needs.md#L117) | Require exact scalar kinds for reflective reads and writes. |
| [D1067](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/rhift-language-needs.md#L120) | Preserve the reflected type in field handles to prevent applying them to another record. |
| [D1068](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/rhift-language-needs.md#L123) | Require a block arm to leave when it cannot supply a match value. |
| [D1069](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/rhift-language-needs.md#L127) | Allow replacement and swapping without discarding a linear obligation. |
| [D1070](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/rhift-language-needs.md#L129) | Use the expected result type when inferring a generic call. |
| [D1071](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/rhift-language-needs.md#L132) | Make lists of linear values responsible for consuming their elements. |
| [D1072](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/rhift-language-needs.md#L214) | Require public fields in a dynamic library table so reflection cannot leave a private entry uninitialized. |
| [D1073](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/rhift-language-needs.md#L217) | Expose optionality and external names in field descriptors for binders and serializers. |
| [D1074](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/rhift-language-needs.md#L221) | Check a generic loader's table once the concrete type is known for each instance. |
| [D1075](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/rhift-language-needs.md#L139) | Start constant functions with integer and boolean operations. |
| [D1076](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/rhift-language-needs.md#L142) | Check constants that call functions after checking the corresponding constant function bodies. |
| [D1077](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/rhift-language-needs.md#L145) | Match runtime arithmetic and conversion checks during constant evaluation. |
| [D1078](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/rhift-language-needs.md#L148) | Round floating-point constant evaluation at each operation to preserve runtime precision. |
| [D1079](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/rhift-language-needs.md#L151) | Include constant function bodies in the module interface so edits invalidate dependent values. |
| [D1080](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/async.md#L120) | Store the wake dispatch table by value to avoid a separate lifetime requirement. |
| [D1081](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/async.md#L122) | Use the packed host layout when passing event records to Linux. |
| [D1082](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/async.md#L124) | Combine registered handles and a wake event in the Windows wait set. |
| [D1083](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/async.md#L128) | Represent the operation returned by an asynchronous call as a noncopyable value. |
| [D1084](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/async.md#L133) | Detect polling a completed operation or an invalid state. |
| [D1085](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/async.md#L135) | Track live frame fields explicitly so cancellation can clean up partially initialized work. |
| [D1086](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/async.md#L138) | Lift suspension points into individual bindings only where the transform preserves evaluation order. |
| [D1087](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/async.md#L147) | Represent a void payload as an empty record so the usual polling path also works for void results. |
| [D1088](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/async.md#L150) | Keep borrowed argument loans in the operation and reject self-borrows across suspension while the frame can move. |
| [D1089](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/async.md#L156) | Allocate the local executor's task table once. |
| [D1090](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/async.md#L164) | Represent a generator call as a distinct noncopyable iterator. |
| [D1091](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/async.md#L172) | Keep resource-specific wait adapters in the library that owns those resources. |
| [D1092](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L811) | Let a destructor handle optional linear fields while enforcing completion at destruction. |
| [D1093](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L820) | Derive linearity from ownership so a guard can borrow a linear value. |
| [D1094](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/library-output.md#L121) | Exclude optional unsafe precondition checks from the panic analysis. |
| [D1095](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/library-output.md#L124) | Allow gate names to use source module paths and package qualifiers without exposing internal module identities. |
| [D1096](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/library-output.md#L127) | Make release checks use the release build's configuration. |
| [D1097](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L829) | Accept the invariant comment at the declaration that introduces the unsafe assertion. |
| [D1098](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L832) | Extend constant evaluation to enum variants and their payloads. |
| [D1099](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L836) | Fold reads of composite constants in static assertions. |
| [D1100](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L842) | Reject a wildcard binding where conditional binding requires a name. |
| [D1101](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L839) | Attribute generic instances to their defining analysis unit to preserve incremental editor checks. |
| [D1103](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L868) | Check associated type markers on each binding and carry the guarantees into projections. |
| [D1104](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/module-ergonomics.md#L15) | Expand grouped imports into individual imports during parsing. |
| [D1105](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/module-ergonomics.md#L20) | Report unused imports through linting so normal builds stay quiet. |
| [D1106](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/module-ergonomics.md#L25) | Generalize package visibility to keep implementation details private to a package. |
| [D1107](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/if-expression.md#L12) | Reuse match semantics for a conditional producing a value. |
| [D1112](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/string-format.md#L142) | Give bit-preserving changes of integer signedness explicit method names. |
| [D1113](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/string-format.md#L147) | Resolve scalar type constructors using the associated function syntax. |
| [D1114](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/string-format.md#L151) | Share shortest-round-trip formatting across floating-point precisions. |
| [D1115](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/string-format.md#L156) | Route floating-point interpolation through the standard formatting operation. |
| [D1116](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/string-format.md#L164) | Accept a defined precision syntax for fixed-point output. |
| [D1117](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/string-format.md#L167) | Use stable textual forms for non-finite values. |
| [D1118](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/async.md#L141) | Preserve suspension inside a conditional expression by lifting the relevant control flow. |
| [D1119](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/if-expression.md#L55) | Explain why a conditional in which every arm leaves has no value. |
| [D1120](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/if-expression.md#L58) | Support optional binding in a value-producing conditional. |
| [D1121](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/if-expression.md#L58) | Lower complex arms to statements so their control flow remains explicit. |
| [D1122](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/if-expression.md#L68) | Apply a consistent formatting choice across a chain of conditional arms. |
| [D1123](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/if-expression.md#L87) | Allow an earlier reborrow argument to coexist with reads needed by later arguments. |
| [D1124](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/if-expression.md#L71) | Lift suspension through match expressions while preserving evaluation order. |
| [D1125](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/if-expression.md#L80) | Hoist statement forms only when doing so preserves earlier operand evaluation. |

## Async design proposals

The following entries describe the later async design in `a4a95998e1`.
They record proposals. The [language roadmap](architecture/language-simplification-roadmap.md)
tracks adoption and revisions.

| Record | Decision and rationale |
| --- | --- |
| [D1126](https://github.com/willramanand/crux/blob/a4a95998e17c59a9351760e2de61fa3d0390b451/docs/architecture/async.md#L496) | Rename `task::Context` to `task::Cx` to match its customary argument. |
| [D1127](https://github.com/willramanand/crux/blob/a4a95998e17c59a9351760e2de61fa3d0390b451/docs/architecture/async.md#L497) | Track stable locations across polling and mark parameters requiring stability. |
| [D1128](https://github.com/willramanand/crux/blob/a4a95998e17c59a9351760e2de61fa3d0390b451/docs/architecture/async.md#L499) | Retain the frame-borrow restriction on generators because iterators can move. |
| [D1129](https://github.com/willramanand/crux/blob/a4a95998e17c59a9351760e2de61fa3d0390b451/docs/architecture/async.md#L500) | Make the ambient context available at each poll. |
| [D1130](https://github.com/willramanand/crux/blob/a4a95998e17c59a9351760e2de61fa3d0390b451/docs/architecture/async.md#L502) | Accept explicit context at the blocking entry points. |
| [D1131](https://github.com/willramanand/crux/blob/a4a95998e17c59a9351760e2de61fa3d0390b451/docs/architecture/async.md#L503) | Separate wake and completion facilities to break a module dependency cycle. |
| [D1132](https://github.com/willramanand/crux/blob/a4a95998e17c59a9351760e2de61fa3d0390b451/docs/architecture/async.md#L504) | Allow shielded asynchronous cleanup at scope exit. |
| [D1133](https://github.com/willramanand/crux/blob/a4a95998e17c59a9351760e2de61fa3d0390b451/docs/architecture/async.md#L506) | Postpone asynchronous deferred statements in the initial design. |
| [D1134](https://github.com/willramanand/crux/blob/a4a95998e17c59a9351760e2de61fa3d0390b451/docs/architecture/async.md#L507) | Run synchronous deferred cleanup on abort as well as normal exit. |
| [D1135](https://github.com/willramanand/crux/blob/a4a95998e17c59a9351760e2de61fa3d0390b451/docs/architecture/async.md#L508) | Keep combinators inline and drop losing operations on selection. |
| [D1136](https://github.com/willramanand/crux/blob/a4a95998e17c59a9351760e2de61fa3d0390b451/docs/architecture/async.md#L509) | Bound the number of tasks in an executor-backed group. |
| [D1137](https://github.com/willramanand/crux/blob/a4a95998e17c59a9351760e2de61fa3d0390b451/docs/architecture/async.md#L511) | Give users a way to name an operation's concrete type. |
| [D1138](https://github.com/willramanand/crux/blob/a4a95998e17c59a9351760e2de61fa3d0390b451/docs/architecture/async.md#L512) | Use static dispatch for asynchronous interface methods and explicit erasure for dynamic calls. |
| [D1139](https://github.com/willramanand/crux/blob/a4a95998e17c59a9351760e2de61fa3d0390b451/docs/architecture/async.md#L513) | Support asynchronous closures and function items as callable values. |
| [D1140](https://github.com/willramanand/crux/blob/a4a95998e17c59a9351760e2de61fa3d0390b451/docs/architecture/async.md#L514) | Integrate stream iteration with asynchronous generators. |
| [D1141](https://github.com/willramanand/crux/blob/a4a95998e17c59a9351760e2de61fa3d0390b451/docs/architecture/async.md#L515) | Introduce explicit indirection for recursive asynchronous operations. |
| [D1142](https://github.com/willramanand/crux/blob/a4a95998e17c59a9351760e2de61fa3d0390b451/docs/architecture/async.md#L516) | Run the asynchronous entry point on a local executor with signal-driven cancellation. |
| [D1143](https://github.com/willramanand/crux/blob/a4a95998e17c59a9351760e2de61fa3d0390b451/docs/architecture/async.md#L517) | Start with per-reactor timer heaps and measure before considering a timer wheel. |
| [D1144](https://github.com/willramanand/crux/blob/a4a95998e17c59a9351760e2de61fa3d0390b451/docs/architecture/async.md#L518) | Separate readiness-based input and output from owned-buffer completion APIs. |
| [D1145](https://github.com/willramanand/crux/blob/a4a95998e17c59a9351760e2de61fa3d0390b451/docs/architecture/async.md#L519) | Give blocking work an explicit pool with bounded thread growth. |
| [D1146](https://github.com/willramanand/crux/blob/a4a95998e17c59a9351760e2de61fa3d0390b451/docs/architecture/async.md#L520) | Defer a dedicated grammar for `tasks { spawn }` blocks. |
| [D1147](https://github.com/willramanand/crux/blob/a4a95998e17c59a9351760e2de61fa3d0390b451/docs/architecture/async.md#L521) | Keep existing SQL workarounds pending the planned module split and comparison. |

## Decisions with project prefixes

The project prefixes form separate sequences. The same D-C293 number
was used for both collection method syntax and map entry borrowing.
The two CI1 records cite the implementing commits directly because the
design notes did not record those decisions. The P3 group records work
on the retired experimental frontend.

### Modules, libraries and packages

| Record | Decision and rationale |
| --- | --- |
| [D-B3](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/std-organization.md#L138) | Enforce module path case even on case-insensitive file systems so imports stay portable. |
| [D-B4](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/std-organization.md#L143) | Let integer entry points return a status and convert that status to the host C ABI. |
| [D-B5](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/std-organization.md#L147) | Accept a signed 64-bit exit code to avoid casts for common integer widths. |
| [D-B6](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/std-organization.md#L150) | Build each external test as a separate entry point using the root package's source tree. |
| [D-B8](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/std-organization.md#L166) | Let borrowed values meet their referent's bound to avoid repeated explicit view conversions. |
| [D-B13](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/std-organization.md#L196) | Expose fallible allocation through `try new` so callers can handle allocation failure. |
| [D-B15](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/concurrency.md#L279) | Start with a single synchronized queue to share tasks among workers. |
| [D-B18](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/packages.md#L95) | Isolate package resolution from machine-specific Git configuration and interactive prompts. |
| [D-B19](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/packages.md#L109) | Resolve updates from manifests so prior selections do not prevent upgrades. |
| [D-B20](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/packages.md#L118) | Use one workspace manifest to identify member packages and coordinate their shared lock. |

### Vendoring, layout and native calls

| Record | Decision and rationale |
| --- | --- |
| [D-C1](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-tooling.md#L42) | Preserve relative paths through parent directories so sibling dependencies remain portable. |
| [D-C2](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-tooling.md#L47) | Test Boolean ABI behavior at the IR boundary until source-level C declarations are available. |
| [D-C4](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vendored-c.md#L122) | Prefix symbols through injected headers, reserving object rewriting for assembly outside their reach. |
| [D-C5](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vendored-c.md#L125) | Include the dependency version in the symbol prefix to separate toolchains in one process. |
| [D-C8](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vendored-c.md#L131) | Distribute notices alongside every output that links vendored libraries. |
| [D-C10](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vendored-c.md#L134) | Build the portable compression path first with an explicit source list to minimize build dependencies. |
| [D-C11](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vendored-c.md#L138) | Address cached downloads by digest so builds can share verified archives. |
| [D-C13](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vendored-c.md#L143) | Preserve word boundaries when converting library names into legal C symbol prefixes. |
| [D-C14](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vendored-c.md#L145) | Include the generated prefix header from public headers so callers use the renamed symbols. |
| [D-C18](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vendored-c.md#L158) | Disable assembly for the initial AWS-LC build. D-C25 later enables it on supported targets. |
| [D-C19](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vendored-c.md#L164) | Use operating system entropy so the build needs no additional entropy library. |
| [D-C20](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vendored-c.md#L167) | Use AWS-LC's own prefix mechanism to keep declarations consistent with renamed definitions. |
| [D-C21](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vendored-c.md#L172) | Exclude runtime-provided inline functions from the library's private symbol namespace. |
| [D-C22](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vendored-c.md#L176) | Prefix weak allocator references to prevent accidental binding to host symbols. |
| [D-C24](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vendored-c.md#L182) | Ship TLS support separately and avoid a dependency on the host C++ runtime. |
| [D-C25](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vendored-c.md#L216) | Enable upstream pre-generated assembly by default on x86-64 Windows and Linux. |
| [D-C26](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vendored-c.md#L225) | Pin the HTTP and DNS dependencies and narrow curl's protocol set. |
| [D-C27](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vendored-c.md#L229) | Match the Windows size type and static linkage macros between HTTP libraries and callers. |
| [D-C28](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vendored-c.md#L233) | Accept the needed Windows system import libraries because they do not select a C runtime. |
| [D-C29](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vendored-c.md#L239) | Extend renaming to public declarations that follow the recipe's symbol patterns. |
| [D-C30](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vendored-c.md#L244) | Defer automatic content decoding because the native compression API needs an adapter. |
| [D-C31](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vendored-c.md#L252) | Use the native Windows root store so applications inherit system trust settings. |
| [D-C32](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vendored-c.md#L260) | Install archives, dependency metadata and notices together under the toolchain prefix. |
| [D-C34](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vendored-c.md#L269) | Name the notice file after the output to keep sibling programs' notices separate. |
| [D-C35](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vendored-c.md#L273) | Record which standard modules need each C library so only used modules pull them in. |
| [D-C36](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vendored-c.md#L280) | Require the notice file on cache hits. D-C38 subsequently permits input manifests. |
| [D-C37](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vendored-c.md#L284) | Include internal vendor configuration in the link identity to invalidate incompatible outputs. |
| [D-C38](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vendored-c.md#L286) | Record linked archives and notice files in the manifest so an unchanged build can skip linking. |
| [D-C39](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vendored-c.md#L291) | Keep unused section removal enabled in debug builds to control output size. |
| [D-C40](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vendored-c.md#L299) | Give functions separate sections so the linker can remove unreachable code independently. |
| [D-C41](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vendored-c.md#L314) | Compare cold builds under different absolute parents to test path independence. |
| [D-C44](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-fmt-s1.md#L135) | Parse syntactic roles and statement boundaries to reproduce the reference formatter's choices. |
| [D-C48](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-fmt-s1.md#L144) | Cap interpolation nesting to bound lexer storage and report excessive depth. |
| [D-C49](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-fmt-s1.md#L149) | Skip unparsed constructs during the first layout pass while preserving their boundaries. |
| [D-C50](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-fmt-s1.md#L153) | Separate syntax failure from capacity exhaustion without duplicating compiler error recovery. |
| [D-C51](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/layout-control.md#L254) | Keep established target diagnostic numbers to preserve existing tests and manual references. |
| [D-C52](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/layout-control.md#L256) | Restrict layout attributes to declarations where each directive has an effect. |
| [D-C53](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/layout-control.md#L259) | Derive explicit padding from one layout engine to keep code generation consistent. |
| [D-C54](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/layout-control.md#L261) | Cross-check record layout with C static assertions on every target profile from one host. |
| [D-C55](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/layout-control.md#L263) | Limit explicit alignment by the representation and object format of each target. |
| [D-C57](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/layout-control.md#L269) | Coordinate C record declarations with the interop work to avoid parallel implementations. |
| [D-C58](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/layout-control.md#L272) | Reuse the target C bitfield allocation rule for native records. |
| [D-C59](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/layout-control.md#L274) | Reject byte offsets for bitfields because they cannot describe a field's bit position. |
| [D-C60](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/layout-control.md#L276) | Keep arrays and SIMD vectors distinct in GPU layouts. |
| [D-C62](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/layout-control.md#L288) | Record GPU type mappings first and exercise them when SIMD and half types become available. |
| [D-C63](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/layout-control.md#L290) | Use named conversions for distinct representations so conversions remain explicit and searchable. |
| [D-C65](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L347) | Assign C variadic calls to one implementation shared by both interop milestones. |
| [D-C66](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L349) | Apply C variadic promotions while requiring explicit conversion of nominal representations. |
| [D-C67](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L351) | Verify variadic call shapes against Clang and compare execution on Windows and Linux. |
| [D-C68](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L352) | Limit library search locations to prevent unexpected resolution through relative paths. |
| [D-C69](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L355) | Move the library into the loaded table owner so function pointers stay valid through use. |
| [D-C70](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L359) | Close a library on drop and reopen for hot reload to avoid permanent handles. |
| [D-C71](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L361) | Use the MSVC member return convention for COM aggregates regardless of the header spelling. |
| [D-C72](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L363) | Preserve the signed result code so failures and positive COM success states remain distinguishable. |
| [D-C73](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L365) | Permit instance-specific internal C entry points for generic COM dispatch tables. |
| [D-C74](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L367) | Keep annotated guarantees in generated wrappers so raw declarations preserve C semantics. |
| [D-C75](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L369) | Require interface-specific SDK evidence for sharing and transfer assertions in COM bindings. |

### Editor behavior and language design

| Record | Decision and rationale |
| --- | --- |
| [D-C78](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L374) | Allow calls through C variadic pointers so dynamically loaded variadic functions remain usable. |
| [D-C85](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-fmt-s1.md#L177) | Make annotation boundaries match the reference formatter to preserve statement grouping. |
| [D-C98](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-r3d.md#L236) | Show the interface requirement first and list implementations when navigating a bound call. |
| [D-C99](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-r3d.md#L240) | Put the reason a type fails the Plain check in the checker diagnostic itself. |
| [D-C100](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-r3d.md#L244) | Nest a destructor under its type so the symbol tree reflects ownership. |
| [D-C101](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-r3d.md#L249) | Give checked constant parameters semantic highlighting where their declarations are supported. |
| [D-C103](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-r3d.md#L259) | Restrict the initial safety hint to comments immediately above a standalone unsafe block. |
| [D-C109](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-r3d.md#L263) | Extend the hint to unsafe expressions by reading comments above the containing line. |
| [D-C111](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-r3d.md#L271) | Refuse a rename when broken files may hide references from the workspace index. |
| [D-C112](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-r3d.md#L278) | Preserve raw string bytes during newline normalization so formatting cannot change values. |
| [D-C116](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-r3d.md#L297) | Stop an incomplete interpolation at a terminating semicolon to avoid coloring subsequent statements. |
| [D-C118](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/game-ergonomics.md#L201) | Describe a receiver's borrowed fields so unrelated fields remain usable during a method loan. |
| [D-C121](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/game-ergonomics.md#L210) | Wait for reference structures before measuring the cost of keeping multiple borrows in one scope. |
| [D-C123](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/game-ergonomics.md#L213) | Put general place swapping in the memory module alongside storage operations. |
| [D-C125](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/game-ergonomics.md#L226) | Allow replacement of a noncopyable cell value because setting drops the previous value. |
| [D-C126](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/game-ergonomics.md#L228) | Permit obtaining the raw pointer safely while requiring an unsafe operation to dereference it. |
| [D-C128](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/game-ergonomics.md#L232) | Confine main-thread mutable access to a closure so references cannot escape the access window. |
| [D-C129](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/game-ergonomics.md#L235) | Verify the thread before touching the re-entry flag to avoid cross-thread access to it. |
| [D-C130](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simplicity-review.md#L420) | Diagnose the obsolete linear bound with a rewrite to preserve one declaration spelling. |
| [D-C200](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simplicity-review.md#L282) | Replace named arguments and parameter defaults with contextual options records and field defaults. D-E3-2 supersedes the parameter-default portion only; named arguments remain excluded. |
| [D-C202](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simplicity-review.md#L286) | Keep tuple positions anonymous and use records when elements need names. |
| [D-C203](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simplicity-review.md#L287) | Use enumeration for indexed iteration so arrays and slices can still use a fast loop. |
| [D-C204](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simplicity-review.md#L288) | Use a swap operation instead of destructuring assignment to avoid ambiguous moves. |
| [D-C205](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simplicity-review.md#L289) | Use range indexing as the single slicing operation. |
| [D-C206](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simplicity-review.md#L305) | Require explicit discard and protect linear and must-use values in ignored pattern positions. |
| [D-C207](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simplicity-review.md#L306) | Infer a borrowed tuple's storage restrictions from its contents. |
| [D-C208](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simplicity-review.md#L307) | Require a slice or an explicit array borrow for variadic pass-through to keep packing unambiguous. |
| [D-C210](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simplicity-review.md#L313) | Check generic wrapping at declaration time to prevent ambiguous conversions after substitution. |
| [D-C211](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simplicity-review.md#L314) | Apply wrapping uniformly to result expressions regardless of whether a call produced them. |
| [D-C213](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simplicity-review.md#L316) | Allow deferred ownership of a linear value only when the deferred call consumes it. |
| [D-C214](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simplicity-review.md#L324) | Guard main-thread access against re-entry to prevent simultaneous mutable references. |
| [D-C215](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simplicity-review.md#L328) | Add replacement and swapping to cells so noncopyable values can be exchanged. |
| [D-C216](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simplicity-review.md#L293) | Use a linear parameter modifier to distinguish ownership restrictions from capabilities. |
| [D-C217](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simplicity-review.md#L411) | Namespace build embedding operations. The later review retained inline keywords at that stage. |
| [D-C218](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simplicity-review.md#L290) | Keep wrapping operators as the sole spelling for wrapping arithmetic. |
| [D-C219](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simplicity-review.md#L317) | Preserve general C-style loops and suggest a range for simple counters. |
| [D-C220](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simplicity-review.md#L318) | Accept half-open and inclusive patterns so ranges work consistently in each position. |
| [D-C221](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simplicity-review.md#L319) | Let conditional and loop bindings use the same pattern grammar. |
| [D-C222](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simplicity-review.md#L332) | Record concepts added and retired to make language growth reviewable. |

### Testing, interoperability and formatting

| Record | Decision and rationale |
| --- | --- |
| [D-C226](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/core-ergonomics.md#L176) | Compare decoded test names within a module so different escapes cannot hide duplicates. |
| [D-C227](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/core-ergonomics.md#L178) | Offer a runnable per test in Zed while exact test selection is pending. |
| [D-C231](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/core-ergonomics.md#L222) | Derive the embedding limit from constant representation capacity. |
| [D-C236](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L128) | Generate named C imports from manifest header and preprocessing settings. |
| [D-C237](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L130) | Allow an explicit module path to integrate generated bindings into an existing namespace. |
| [D-C239](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L483) | Require an unsafe call through a C function pointer because the pointer erases the target's guarantees. |
| [D-C240](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L518) | Default C enum storage to the ordinary C integer representation. |
| [D-C241](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L541) | Require an explicit import marker for Windows DLL data because access uses an indirection. |
| [D-C242](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L574) | Use ASCII C identifiers for link names to match ordinary foreign declarations. |
| [D-C245](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L115) | Report the error at the offending parameter so the programmer can repair the declaration. |
| [D-C246](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L305) | Preserve the original first borrow source and store additional sources separately to limit migration. |
| [D-C249](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-fmt-s1.md#L200) | Grow formatter tables on demand while retaining a separate count of live entries. |
| [D-C250](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/agents/crux-for-agents.md#L532) | Explain foreign syntax with a related note while keeping existing diagnostic codes. |
| [D-C251](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L617) | Treat C pointer parameters and results as nullable because C permits null at those boundaries. |
| [D-C253](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L660) | Bind C bitfields with layout directives to preserve native record layout. |
| [D-C255](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L698) | Preserve pointer field width in C records because the optional representation would change layout. |
| [D-C258](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-fmt-s1.md#L207) | Match the human-facing formatter command line so the replacement can serve existing workflows. |
| [D-C261](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-fmt-s1.md#L225) | Select the Crux formatter after optimized measurements met the performance condition. |
| [D-C262](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/Crux_Language_Spec.md#L629) | Provide NUL-terminated C and wide literals and reject interior NULs to prevent silent truncation. |
| [D-C263](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-fmt-s1.md#L529) | Reverse the test-only build rule and install the formatter alongside the driver. |
| [D-C264](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/core-ergonomics.md#L295) | Infer one integer type for both loop bounds to avoid implicit conversion between unrelated types. |
| [D-C265](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/core-ergonomics.md#L327) | Select iteration lowering after type checking so array, range and iterator forms share syntax. |
| [D-C266](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/core-ergonomics.md#L357) | Show the loop suggestion in editors and opt-in command-line lint to keep existing builds quiet. |
| [D-C267](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/core-ergonomics.md#L389) | Treat a split UTF-8 sequence as an invalid text slice boundary. |
| [D-C268](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/core-ergonomics.md#L422) | Represent range values with standard records while compiling range iteration directly as counting loops. |
| [D-C270](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L924) | Omit raw multiline C literals because ordinary names and keys already fit quoted literals. |
| [D-C271](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L962) | Initially restrict C views to static literals. D785 adds ordinary owner loans through reference structures. |
| [D-C275](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L945) | Defer owner-backed C views until the checker can tie them to their owners. |
| [D-C280](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L994) | Restrict byte literals to ASCII source characters so encoded byte counts are unambiguous. |
| [D-C281](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L996) | Let hexadecimal byte escapes cover all 256 values without broadening character literal syntax. |
| [D-C282](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L998) | Keep byte strings distinct from Unicode text by requiring explicit bytes for non-ASCII input. |

### Standard library and ownership

| Record | Decision and rationale |
| --- | --- |
| [D-C284](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-fmt-s1.md#L260) | Provide free functions while built-in types cannot declare standard library methods. |
| [D-C288](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L808) | Initially restrict C imports to the graph root so dependency imports cannot silently bypass package checks. |
| [D-C289](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r5-alloc-collections.md#L342) | Implement sets with a zero-sized map value to reuse probing, growth and allocation. |
| [D-C292](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/collections-r5c.md#L324) | Require the standard unit defining a sealed method to be loaded before resolving that method. |
| [D-C293](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r5-alloc-collections.md#L830) (entries) | Borrow each result from its map entry so two results cannot claim disjoint access to the same slot. |
| [D-C293](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/collections-r5c.md#L349) (methods) | Keep the existing free functions beside the methods for formatter and standard library callers. |
| [D-C294](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/collections-r5c.md#L368) | Keep conditional conformance declarations in the owning module and preserve parameter order. |
| [D-C295](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/collections-r5c.md#L398) | Recognize interpolation handlers through a standard marker so printing can choose its target type. |
| [D-C296](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/collections-r5c.md#L396) | Put built-in declarations in the runtime namespace alongside other compiler-recognized operations. |
| [D-C302](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/build-config.md#L160) | Base custom profiles on the selected development or release defaults. |
| [D-C303](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/build-config.md#L162) | Separate feature declaration from enablement so declared but disabled features are distinguishable. |
| [D-C304](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simplicity-audit.md#L140) | Let user types supply a text view through a standard description interface. |
| [D-C305](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simplicity-audit.md#L148) | Retire obsolete implementation blocks and pre-rename project formats to remove legacy parsing paths. |
| [D-C307](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simplicity-audit.md#L153) | Remove error-only defer syntax and point callers to explicit cleanup mechanisms. |
| [D-C308](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/build-config.md#L165) | Validate target feature spelling without requiring every compiler to know every future feature. |
| [D-C314](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/sa12-store-loans.md#L18) | Infer possible stores from generic reference signatures so the rule covers ordinary library calls. |
| [D-C315](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/sa12-store-loans.md#L45) | Restrict store tracking to shapes with known loan positions. D1023 later expands this to container stores. |
| [D-C316](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/sa12-store-loans.md#L75) | Postpone relaxing generic stores until loan origins are tracked. D1025 later covers eligible container stores. |
| [D-C317](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/sa12-store-loans.md#L66) | Apply the signature rule to replacement and swapping without naming either operation in the checker. |
| [D-C318](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L480) | Permit phantom parameters without a special marker or unused-parameter warning. |
| [D-C319](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L277) | Reject heap allocation of a linear value when the owner cannot discharge its cleanup obligation. |
| [D-C320](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L279) | Protect linear places from overwriting except when refilling a previously moved field. |
| [D-C321](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L281) | Require an explicit linear parameter to accept a linear argument in a record or enum. |
| [D-C322](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L283) | Classify error exits syntactically so computed results do not implicitly suspend linear obligations. |
| [D-C323](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L507) | Drop unbound rest fields at the end of destructuring, alongside the temporary. |
| [D-C326](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L212) | Treat explicit linear enums symmetrically with linear records. |
| [D-C327](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L214) | Keep by-value matching on destructor enums restricted until consumption can preserve cleanup. |
| [D-C329](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/hx1-hardening.md#L221) | Check the allocator dispatch slot assumption at runtime to detect layout changes. |
| [D-C331](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/hx1-hardening.md#L235) | Reject multiply linked embedded files because another path may refer to the same content. |

### Bindings and code generation

| Record | Decision and rationale |
| --- | --- |
| [D-C352](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L426) | Seal COM representations to keep ordinary code from fabricating or copying interface objects. |
| [D-C353](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L430) | Require an unsafe interface assertion because a false COM declaration could invalidate a safe cast. |
| [D-C354](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L432) | Permit a safe wrapper only when each parameter is justified by its type and annotations. |
| [D-C355](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L439) | Allow reviewed overrides to retain an unsafe wrapper even when annotations appear sufficient. |
| [D-C356](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L450) | Accept initialized mutable output storage to keep ordinary calls simple at the cost of initialization. |
| [D-C357](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L452) | Recognize MIDL direction annotations so generated headers receive equivalent handling. |
| [D-C358](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L457) | Treat size annotations as evidence that a single referenced value may be insufficient. |
| [D-C359](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L464) | Withhold automatic reference conversions when an integer may specify a buffer length. |
| [D-C360](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L469) | Treat integer representations of addresses as pointers when deciding whether a wrapper is safe. |
| [D-C361](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L474) | Apply character buffer checks to output parameters as well as inputs. |
| [D-C362](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L477) | Do not infer a short borrow for an aggregation controller that the inner COM object keeps. |
| [D-C363](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L488) | Require evidence before borrowing an interface because some COM calls retain pointers without adding a reference. |
| [D-C364](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/codegen-control.md#L176) | Limit initial vectorcall support to argument shapes with a known register convention. |
| [D-C365](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/codegen-control.md#L178) | Preserve the written ABI in function pointer identity even on targets with matching call sequences. |
| [D-C366](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/codegen-control.md#L180) | Defer generic C function bodies until instance-specific foreign entry points can be emitted. |
| [D-C369](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/codegen-control.md#L183) | Recognize fully applied generic function values before closing delimiters without new syntax. |
| [D-C370](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L504) | Add a separate C zero-initialization operation to preserve the stricter guarantees of Plain. |
| [D-C371](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L510) | Merge foreign imports only when their resolved call signatures match. |
| [D-C372](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L515) | Derive binding identity from generation inputs so the same content works in different directories. |
| [D-C373](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L519) | Use uninitialized storage for foreign out-parameters until a successful call establishes a valid handle. |
| [D-C374](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L523) | Map 64-bit constants to fixed-width integers to avoid dependence on the host's C integer model. |
| [D-C375](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L529) | Generate nested record declarations so anonymous C members retain their storage layout. |
| [D-C376](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/codegen-control.md#L191) | Lower reachable functions on demand while retaining C exports as independent roots. |
| [D-C377](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L155) | Use C record wrappers for linear algebra values to keep the external layout explicit. |
| [D-C378](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L161) | Fix operation order and avoid contraction to make linear algebra results reproducible. |
| [D-C379](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/library-output.md#L100) | Treat library output as a build mode to reuse the package build workflow. |
| [D-C380](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/library-output.md#L102) | Export only declarations marked for C so ordinary package visibility never changes the ABI. |
| [D-C382](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/library-output.md#L106) | Generate a header with layout assertions so consumers detect mismatches during compilation. |
| [D-C386](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L538) | Propagate status annotations to derived interfaces that share the complete base slot prefix. |
| [D-C387](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/library-output.md#L108) | Limit a library's C API to the root package's explicit exports. |
| [D-C389](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/library-output.md#L115) | Scope allowed panic paths by operating system so exceptions do not spill across targets. |
| [D-C390](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/library-output.md#L117) | Share panic policy settings between the command line and the root library manifest. |
| [D-C394](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L281) | Map NEON types directly to SIMD types to avoid redundant wrappers. |
| [D-C395](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L296) | Require immediate operands to be constant expressions and diagnose invalid ranges at the call. |
| [D-C396](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L167) | Generate precision variants from a common source to keep the linear algebra implementations aligned. |
| [D-C397](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L286) | Lower fast math through a compiler operation to share one instruction sequence across uses. |
| [D-C398](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L545) | Allow generic C records for implementing COM objects with instance-specific fields. |
| [D-C399](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L559) | List queryable base interfaces explicitly and verify each has a known interface identifier. |

### Imports and link inputs

| Record | Decision and rationale |
| --- | --- |
| [D-CI1-1](https://github.com/willramanand/crux/blob/e2bb2542e053c59147408514acb5c23bee005281/src/project_main.cpp#L177) | Retain the vendored table and report header drift when a normal build cannot regenerate bindings. |
| [D-CI1-2](https://github.com/willramanand/crux/blob/c7ff90884a95be96202ee3b10d4808533e336d6b/src/bind_c/bind_c.hpp#L12) | Hash binding options separately so configuration changes can be detected without loading libclang. |
| [D-CI2-1](https://github.com/willramanand/crux/blob/3d84461653af4ce291f9cdad7e85bd7cd70f9c14/docs/architecture/project-link-inputs.md#L131) | Link the exact archive path that was hashed to avoid library search order changing the result. |
| [D-CI2-2](https://github.com/willramanand/crux/blob/3d84461653af4ce291f9cdad7e85bd7cd70f9c14/docs/architecture/project-link-inputs.md#L133) | Limit directory resolution to static archives on Unix to avoid recording build paths as runtime dependencies. |
| [D-CI2-3](https://github.com/willramanand/crux/blob/3d84461653af4ce291f9cdad7e85bd7cd70f9c14/docs/architecture/project-link-inputs.md#L135) | Store archive digests in the lock file so locked builds detect changed inputs. |
| [D-CI2-4](https://github.com/willramanand/crux/blob/3d84461653af4ce291f9cdad7e85bd7cd70f9c14/docs/architecture/project-link-inputs.md#L138) | Invalidate the link and no-op result on archive changes without recompiling code. |
| [D-CI2-5](https://github.com/willramanand/crux/blob/3d84461653af4ce291f9cdad7e85bd7cd70f9c14/docs/architecture/project-link-inputs.md#L139) | Warn on a dynamic-runtime library so callers can assess compatibility without blocking every such build. |
| [D-CI2-6](https://github.com/willramanand/crux/blob/3d84461653af4ce291f9cdad7e85bd7cd70f9c14/docs/architecture/project-link-inputs.md#L140) | Reject conflicting resolutions of a library name so package order cannot change the linked archive. |
| [D-CI2-7](https://github.com/willramanand/crux/blob/3d84461653af4ce291f9cdad7e85bd7cd70f9c14/docs/architecture/project-link-inputs.md#L142) | Key lock records by owning package so rebuilding one workspace member preserves the others. |
| [D-CI3-1](https://github.com/willramanand/crux/blob/83f798ad99f13e01fcf603bed619fd728beb66a9/docs/architecture/dylib-interop-gaps.md#L20) | Generate an optional reflected function table from a C header for dynamic loading. |
| [D-CI3-2](https://github.com/willramanand/crux/blob/83f798ad99f13e01fcf603bed619fd728beb66a9/docs/architecture/dylib-interop-gaps.md#L30) | Check methods before function pointer fields to preserve existing call resolution. |
| [D-CI3-3](https://github.com/willramanand/crux/blob/83f798ad99f13e01fcf603bed619fd728beb66a9/docs/architecture/dylib-interop-gaps.md#L37) | Query and compare the library's ABI version before relying on the loaded interface. |
| [D-CI3-4](https://github.com/willramanand/crux/blob/83f798ad99f13e01fcf603bed619fd728beb66a9/docs/architecture/dylib-interop-gaps.md#L44) | Document dependency failures because the Windows loader does not reliably identify the missing import. |

### Ownership, serialization and metadata

| Record | Decision and rationale |
| --- | --- |
| [D-DF1](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L265) | Reuse the obligation checker for linear records without requiring heap allocation. |
| [D-DF2](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L267) | Restrict consuming methods to the type's module so cleanup remains under the owner's control. |
| [D-DF3](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L268) | Extend a borrowed temporary through the containing statement to permit calls without a local binding. |
| [D-DF8](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/dogfood-fixes.md#L275) | Restrict partial array moves and suggest replacement to preserve initialization of every element. |
| [D-GX.2](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vortex-go-gaps.md#L275) | Run one iteration of every benchmark in tests to catch broken benchmark bodies. |
| [D-GX.8](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vortex-go-gaps.md#L281) | Use the SDK import library for the Windows random source. |
| [D-GX.9](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vortex-go-gaps.md#L282) | Randomize the process hash key to limit predictable collisions. |
| [D-GX.16](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vortex-go-gaps.md#L289) | Leave user C symbols unprefixed by default and report conflicting definitions. |
| [D-GX.20](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/std-json.md#L198) | Reject duplicate JSON keys to prevent disagreement between consumers. |
| [D-GX.22](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/std-json.md#L200) | Reject lone surrogates to preserve UTF-8 invariants and tolerate a leading byte order mark. |
| [D-GX.23](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/std-json.md#L201) | Bound JSON nesting and token sizes to limit parser resource use. |
| [D-GX.30](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/std-json.md#L214) | Make comments an opt-in JSON extension so standard parsing stays strict. |
| [D-GX.33](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/std-json.md#L219) | Keep the short error description allocation-free and expose the location separately. |
| [D-GX.60](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vortex-net-crypto.md#L353) | Use certificate pinning for initial trust while retaining verification. |
| [D-GX.61](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vortex-net-crypto.md#L355) | Limit the first transport implementation to QUIC v1 without early data or resumption. |
| [D-GX.75](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vortex-net-crypto.md#L377) | Supply portable standard C declarations so binding generation can run consistently across hosts. |
| [D-GX.79](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/user-annotations.md#L251) | Declare annotations on ordinary records to avoid a dedicated declaration keyword. |
| [D-GX.85](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/user-annotations.md#L260) | Expose public metadata by default and keep private field inspection within the defining module. |
| [D-GX.91](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/user-annotations.md#L271) | Apply constant-condition folding consistently even outside compile-time loops. |

### Target configuration and vector operations

| Record | Decision and rationale |
| --- | --- |
| [D-H4.2](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/memory-model.md#L142) | Express conditional markers with explicit bounds so eligibility can differ from that of the arguments. |
| [D-H4.3](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/memory-model.md#L144) | Provide atomic operations in the compiler to avoid a runtime ordering switch in debug builds. |
| [D-H4.5](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/memory-model.md#L147) | Leave pointer fetch arithmetic outside the initial atomic API. |
| [D-H4.6](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/memory-model.md#L148) | Recognize a limited constructor set until constant functions can express initialization directly. |
| [D-H4.8](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/memory-model.md#L150) | Avoid requiring out-of-line atomic helpers on AArch64. |
| [D-H5.1](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/build-config.md#L148) | Group condition combinators in the target namespace to keep build predicates distinguishable. |
| [D-H5.2](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/build-config.md#L149) | Accept planned target values as false so cross-target conditions can be written in advance. |
| [D-H5.3](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/build-config.md#L150) | Reserve CPU and target feature policy for the root package. |
| [D-H5.4](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/build-config.md#L151) | Maintain a CPU capability table because the LLVM C interface lacks the required query. |
| [D-H5.5](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/build-config.md#L152) | Bound manifest feature counts and name lengths to constrain processing. |
| [D-H5.6](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/build-config.md#L153) | Store default resolution in the lock and put command-line choices in the plan and cache keys. |
| [D-H5.7](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/build-config.md#L154) | Let the root define inherited profiles so dependencies can rely on stable base modes. |
| [D-H5.8](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/build-config.md#L155) | Record conditional inputs per compilation unit to avoid invalidating unrelated interfaces. |
| [D-H5.9](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/build-config.md#L156) | Keep conditional blocks single-sided without an alternative branch. |
| [D-H5.10](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/build-config.md#L157) | Preserve variant numbering across configurations to stabilize discriminants. |
| [D-H5.11](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/build-config.md#L158) | Repeat a variant's conditions on its arms so the checker can validate configurations independently. |
| [D-H5.12](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/build-config.md#L159) | Let standalone builds enable a feature without requiring a package manifest. |
| [D-H6.1](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/codegen-control.md#L151) | Emit explicit calling convention attributes only for deviations from the target default. |
| [D-H7.1](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L122) | Bound vector lane counts to keep legalization within representable sizes. |
| [D-H7.2](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L124) | Follow LLVM vector padding and exclude padded representations from Plain. |
| [D-H7.3](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L126) | Pass large vectors indirectly to keep the call ABI independent of enabled CPU features. |
| [D-H7.4](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L129) | Define numeric minimum and maximum behavior for NaNs and signed zeros to ensure deterministic results. |
| [D-H7.5](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L131) | Check decimal midpoints exactly to prevent double rounding of half-precision literals. |
| [D-H7.6](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L134) | Allow tests to mask detected CPU features without inventing unsupported hardware capabilities. |
| [D-H7.7](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L136) | Keep vendor intrinsics in compiler tables so ordinary programs avoid parsing unused declarations. |
| [D-H7.8](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L139) | Derive valid feature names from the pinned backend's target-specific list. |
| [D-H7.10](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L142) | Package math functions separately so linking extracts only the operations a program uses. |
| [D-H7.11](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L147) | Make approximate operations explicit through a library namespace to keep surrounding arithmetic predictable. |
| [D-H7.12](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L150) | Initially propose distinct vector types for linear algebra. D-C377 switches to C record wrappers. |
| [D-H7.13](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L175) | Compare debug math performance with an equivalent C++ workload before forcing inlining. |

### Build performance and frontend experiments

| Record | Decision and rationale |
| --- | --- |
| [D-P2.3](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/fast-builds-p2.md#L141) | Stop invalidation at the interface boundary while including layout, generic and inline bodies in that boundary. |
| [D-P2.7](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/fast-builds-p2.md#L147) | Keep checking tests in development builds and rely on reuse for unchanged test bodies. |
| [D-P2.10](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/fast-builds-p2.md#L150) | Compare equivalent Crux and C++ Vortex workloads and leave the optional Rust reference outside the gate. |
| [D-P2.14](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/fast-builds-p2.md#L159) | Keep the original performance target visible when structural work remains. |
| [D-P2.20](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/fast-builds-p2.md#L163) | Use a conservative textual set of referenced units to avoid omitting an interface dependency. |
| [D-P2.30](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/fast-builds-p2.md#L198) | Copy eligible bodies into optimized module units to preserve cross-module optimization. |
| [D-P2.31](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/fast-builds-p2.md#L204) | Record dependencies on copied functions to invalidate optimized code incrementally. |
| [D-P2.32](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/fast-builds-p2.md#L210) | Keep the previously copied bodies in summaries so later builds can reconstruct optimized units. |
| [D-P2.33](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/fast-builds-p2.md#L217) | Increase allocator padding on glibc to reduce repeated arena growth work. |
| [D-P2.34](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/fast-builds-p2.md#L221) | Request full execution speed on Windows to reduce throttling of background builds. |
| [D-P2.35](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/fast-builds-p2.md#L224) | Separate optimization level from profile selection so developers can tune either independently. |
| [D-P2.36](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/fast-builds-p2.md#L232) | Retain loop unrolling in the intermediate optimization level while keeping vectorization disabled. |
| [D-P2.40](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/fast-builds-p2.md#L241) | Prefetch in parallel but preserve serial traversal for deterministic loading and diagnostics. |
| [D-P2.42](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/fast-builds-p2.md#L249) | Check borrowing in parallel by unit to isolate analysis state and diagnostic writes. |
| [D-P2.49](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/fast-builds-p2.md#L270) | Assign each unoptimized generic instance to one code generation unit to avoid duplicate definitions. |
| [D-P2.50](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/fast-builds-p2.md#L274) | Give shared instances access to their closure functions and asynchronous poll operations. |
| [D-P2.51](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/fast-builds-p2.md#L276) | Retain conservative dependencies in caller keys to avoid stale signatures and layouts. |
| [D-P2.52](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/fast-builds-p2.md#L278) | Group instances globally to amortize the fixed cost of generating many small object files. |
| [D-P2.57](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/fast-builds-p2.md#L292) | Compare Windows debug objects because output-specific symbol paths change executable bytes. |
| [D-P3.18](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/frontend-crux.md#L179) | Count a panic in the experimental frontend as a differential failure. |
| [D-P3.33](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/frontend-crux.md#L207) | Feed both checkers the same exported syntax trees to isolate differences in checking. |
| [D-P3.60](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/frontend-crux.md#L319) | Separate dependency traversal decisions from host access to resolution facts. |
| [D-P3.70](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/frontend-crux.md#L684) | Give checked bodies a separate dump section to compare frontend stages. |
| [D-P3.234](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/frontend-crux.md#L1577) | Carry permits and projection positions with the loan so a reference retains its full identity. |

### Collections and threads

| Record | Decision and rationale |
| --- | --- |
| [D-R5c.3](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/collections-r5c.md#L276) | Return an optional borrowed value for lookup and offer a default for copyable values. |
| [D-R5c.4](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/collections-r5c.md#L279) | Provide lazy mapping and filtering as iterator defaults to avoid intermediate collections. |
| [D-R5c.10](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/collections-r5c.md#L288) | Limit built-in type methods to the shipped standard library to prevent competing definitions. |
| [D-R5c.11](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/collections-r5c.md#L291) | Repeat owner parameters only when adding bounds so ordinary methods keep a single spelling. |
| [D-R5c.12](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/collections-r5c.md#L294) | Use stack scratch space for small stable sorts and offer allocation control for larger inputs. |
| [D-R5c.13](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/collections-r5c.md#L298) | Use a contiguous ring for the deque and a separate store when stable addresses are required. |
| [D-R5c.14](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/collections-r5c.md#L300) | Return either the found index or the insertion point because absence is a normal search result. |
| [D-R5c.15](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/collections-r5c.md#L302) | Distinguish fixed capacity from spilling storage so the allocation behavior is explicit. |
| [D-R5c.16](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/collections-r5c.md#L304) | Pack fixed bit sets into words to support efficient population and trailing-zero operations. |
| [D-R5c.17](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/collections-r5c.md#L306) | Start with small B-tree nodes and linear in-node search, then compare measured performance. |
| [D-R8.2](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/concurrency.md#L159) | Detach when the join handle drops so implicit cleanup does not wait for the thread. |
| [D-R8.3](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/concurrency.md#L160) | Give the builder a recoverable creation error while keeping a simpler spawning entry point. |
| [D-R8.4](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/concurrency.md#L161) | Use a shared wait-word design for synchronization across operating systems. |
| [D-R8.5](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/concurrency.md#L162) | Offer guarded and closure-based mutex access without a poisoning state. |
| [D-R8.6](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/concurrency.md#L163) | Start with bounded multiple-producer channels and return an optional value on receive. |
| [D-R8.10](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/concurrency.md#L167) | Identify the main thread at program entry or on first access in library mode. |
| [D-R8.11](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/concurrency.md#L168) | Restrict the initial thread sanitizer configuration to Linux. |
| [D-R8.14](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/concurrency.md#L171) | Use a two-mebibyte default thread stack. |

### Test scheduling and session reuse

| Record | Decision and rationale |
| --- | --- |
| [D-T2.1](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/gate-speed-t1.md#L515) | Run the largest analysis jobs first and collect per-file output to reduce the scheduling tail. |
| [D-T2.2](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/gate-speed-t1.md#L518) | Shard long suites and cap test concurrency while retaining a serial mode. |
| [D-T2.3](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/gate-speed-t1.md#L524) | Spread manual examples across shards by example count to balance test time. |
| [D-T2.4](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/gate-speed-t1.md#L526) | Increase outer hang limits for slow tests without relaxing their behavioral assertions. |
| [D-T2.5](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/gate-speed-t1.md#L529) | Limit simultaneous heavy checks to avoid resource contention between worktrees. |
| [D-T2.6](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/gate-speed-t1.md#L534) | Report missed performance targets separately from mandatory checks so outstanding goals stay visible. |
| [D-T2.7](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/gate-speed-t1.md#L537) | Supply initial test cost hints so new build trees can schedule long suites early. |
| [D-T2.8](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/gate-speed-t1.md#L540) | Give large conformance suites more wall time while preserving individual test limits. |
| [D-T2.9](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/gate-speed-t1.md#L542) | Run timing-sensitive tests in isolation to prevent unrelated workloads distorting their measurements. |
| [D-TR-1](https://github.com/willramanand/crux/blob/5cd55a1ef67989c674b822accf591d4bdd65989a/docs/architecture/sql-native-drivers.md#L338) | Require a session reset on each pooled TDS lease to isolate borrowers without an extra round trip. |

### Edition 3 OO syntax and inference

| Record | Decision and rationale |
| --- | --- |
| [D-E3-1](https://github.com/willramanand/agni/blob/6da3c4b7aa754eb9e704cc25e133199fbed8276a/docs/Agni_Language_Spec.md#L218) | Adopt Edition 3 (`language = "2026"` / `--language=2026`) as the default language mode (opt into prior syntax with `language = "legacy"` / `--language=legacy`): implicit receivers (`fn` shared `&Self`, `mut fn` `&mut Self`, `move fn` owned `Self`; `pin self`, field-scoped views `self: &mut T.{...}`, and `drop fn` preserved; `static fn` and explicit non-`pin` `self` retired), unified `::` type-level paths (`fn Type::name`, `fn Self::name`, `Type::CONST`, `Type::Assoc`, `Enum::variant`, `mod::Type::member`), direct conformances (`struct S: I`, `enum E: I`, preserving `enum Code: u16 impl I`, `c enum E: u32 impl I`, and standalone/conditional `impl`), interface composition (`interface Living: Damageable, Healable` with diamond deduplication and cycle/visibility/unsafe-parent checks), explicit field delegation (`struct Player: Living(health)`, single nominal field target, 4-level priority: explicit method -> outer interface default -> delegated field -> missing/`E0416`), shared order-independent inference (numeric defaults, array/`params`/`match`/`if` peer inference), struct field shorthand (`{ x, y }`), and contextual calls (`.create(100)`, `.make<T>(...)`). |
| [D-E3-2](https://github.com/willramanand/agni/blob/6da3c4b7aa754eb9e704cc25e133199fbed8276a/docs/Agni_Language_Spec.md#L236) | Allow trailing constant parameter defaults (`fn in_range(value: i32, low: i32 = 0, high: i32 = MAX_SCORE): bool`) in Edition 3, superseding only the default-parameter portion of `D-C200`; named arguments remain excluded. Eligible direct calls fill omitted trailing defaults; function pointers, closures, and interface dispatch retain full arity. Interface requirements and concrete methods selected for any interface requirement are strictly forbidden from declaring defaults. |
| [D-E3-3](https://github.com/willramanand/agni/blob/6da3c4b7aa754eb9e704cc25e133199fbed8276a/docs/Agni_Language_Spec.md#L244) | Exclude generic `_` placeholders (§5.5) from the grammar (owner decision): 0 of 155 multi-parameter generic declarations across 316 stdlib/examples files need non-trailing `_`. |
| [D-E3-4](https://github.com/willramanand/agni/blob/6da3c4b7aa754eb9e704cc25e133199fbed8276a/docs/Agni_Language_Spec.md#L876) | Adopt shorthand closures (§11.1) in Edition 3 (`language = "2026"`, default): `x => x.active`, `(a, b) => a.key < b.key`, `() => refresh()`, and block form `x => { process(x); }`, with contextual parameter type inference. |
