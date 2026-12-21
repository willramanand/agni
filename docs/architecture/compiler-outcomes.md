# Compiler failure and recovery outcomes

> Status — implemented. Reviewed at `2f3ea77a9`.

A recovery decision belongs to the phase that can restore its state. Preserve
the first diagnostic, its source and report order, and the cleanup performed
while leaving the failed operation. The parser uses explicit recovery results
at the cursor boundary. Other phases still have throwing dependencies.

## Signal inventory

| Family | Producer and consumer | State to preserve |
| --- | --- | --- |
| Expected failure | A lazy body may be unusable. `ParseLazyBody` returns false so its caller can fall back. Project and formatter errors use their command's error adapter. | Keep the original body until a replacement succeeds. Retain the command's diagnostic and exit status. |
| Recoverable diagnostic | `RecordFailure` records a sequenced diagnostic. `Source::fail` also raises `Stop`. Syntax and semantic recovery apply different rules. A semantic use of a failed declaration raises `Poisoned`. | Keep diagnostic order across source merges. Mark a failed declaration and avoid a second diagnostic for its dependent use. |
| Cancellation | `PollCancellation` raises `AnalysisCancelled` for a bound editor request. LSP handlers discard the cancelled analysis. | Unwind the cancellation binding, arena and package spelling scopes. Keep poll points and let cancellation pass through diagnostic recovery. |
| Deferral | `DeferBodyTask` leaves a checker worker when it needs coordinator work. | Unwind the draft scope, discard speculative diagnostics, warnings, effects and instance requests, then return the deferred task and any missing instance request. |
| Resource limit | Parser depth and diagnostic cutoffs report `E0002`. Borrow checking distinguishes `WorkBudgetExceeded` from the per-attempt `DovetailCap`. | Release depth guards. Preserve the charged work and the attempt cap. A cut attempt can switch strategies. An exhausted body budget follows the existing limit diagnostic path. |
| Analysis fallback | A sparse borrow run can raise `AddressedMiss`. | Truncate speculative diagnostics and facts before the dense rerun. Give the rerun its own body budget and account for both runs even on failure. |
| Stale cache | `SummaryStale` reaches `RunWithSummaryRetry` for a file request. | Unwind the first attempt before resetting request state and discarding captured output. Retry once without summaries. A second stale signal escapes. |
| Invariant failure | A bad loan projection or use of an unbound intern pool raises `std::logic_error`. | Keep the internal failure visible. Never publish partial analysis as a successful result. |
| External exception | Allocation, library and worker operations may fail outside the expected control signals. | Release owned resources and join workers before propagating a captured exception. Preserve the coordinator's error selection and publication rules. |

## Syntax recovery

The four catch sites for interface members, declarations, statements and
conditional-expression arms own the decision to resume. The cursor returns
`Recovery::kResume` or `Recovery::kPropagate`. A propagating site rethrows
the original `Stop`. No unrelated exception is translated into a parse error.

1. Discard embeds at or after the failed origin. Statement and declaration
   recovery also clear pending annotations. Interface recovery restores
   the interface's type parameters before scanning for its next member.
2. Only `E0003`, `E0004` and `E0106` permit resynchronization. A fatal
   diagnostic wins over the per-file cutoff. At a nonzero cutoff the next
   `E0002` is reported at the current token before scanning resumes.
3. Keep the declaration placeholder or poisoned interface only after successful
   resynchronization. A failed statement discards pending splices and counts a
   resync so that the function retains its partial-body flag. Bench parameters
   leave scope on success and on unwind.
4. A full parse binds the AST arena for the duration of the parse. Depth and
   cast guards restore their outer values on unwind. A failed function body
   may supply a partial declaration to the enclosing recovery site.

Two narrower adapters also catch `Stop`. The contextual `yield` probe either
preserves the original diagnostic or restores its body mark, layout and local
names before issuing the removed-syntax diagnostic. Lazy materialization
restores diagnostic and warning lengths on failure and checks both span ends
before committing the new body.

## Semantic recovery

A mismatched safety marker still allows the compiler to register the conformance.
`CheckConformanceSafety` records `E0422` or `E0102` through `RecordFailure` and
returns normally. Later uses can find the conformance without producing a
second error. The diagnostic still blocks a successful build.

`RecordFailure` updates the calling thread's failure count and source before
appending the diagnostic. Allocation failures propagate. A matching marker
leaves both the failure record and the diagnostics untouched.

`recover` polls cancellation before entering the declaration. Normal completion
returns true even when the declaration recorded a marker error. A `Stop` from
`Source::fail` makes `recover` check the thread's failure count and source.
It propagates a bare stop, a failure from another source and a limit error.
Its diagnostic cutoff uses the last error's span. These rules are independent
of the parser's token position.

## Verification

The `interface-requirements` CTest checks both marker diagnostics, continued
registration, interleaved sources, cancellation and the cutoff on a subsequent
failure. The cases live in
[RequirementsTests.cpp](../../tests/sema/RequirementsTests.cpp).

The `type-parser` CTest runs the cases in
[ParserTests.cpp](../../tests/syntax/ParserTests.cpp). They check recovery order,
poisoned members, partial bodies, limits and lazy rollback. Use
`analysis-cancel` for cancellation and `borrow-model` and `borrow-diff` for
borrow behavior. When changing a boundary, also exercise the caller's failure,
retry and cleanup paths. Keep exception support enabled across targets with
throwing dependencies.
