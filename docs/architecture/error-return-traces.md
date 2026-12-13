# Error-Return Traces (LD-033)

> Status — implemented. Reviewed at `438388835`.

Cairn provides opt-in debug error-return traces under `--error-traces` with zero cost when disabled (`LD-033` in [language-decision-ledger.md](language-decision-ledger.md#L43) and [language-simplification-design.md](language-simplification-design.md#L441-L445)).

## Design

### Zero-Cost Default (Trace-Off)

When `--error-traces` is not passed:
1. Lowering skips all trace instrumentation (`crux::lowering::error_traces_enabled()` is `false`).
2. `ModuleBuilder` does not declare or reference `@crux_error_trace_record`, no static string constants are added, no instructions are emitted, and `Result` representation, struct layout, and C ABI are unchanged.
3. Generated LLVM IR (`--emit-llvm`) is byte-identical to a build without error tracing, and `fast_x64` eligibility is unaffected.
4. In `runtime/panic.c`, `crux_error_trace_record`, the thread-local trace storage, and inspection helpers live in separate sections (`-ffunction-sections -fdata-sections`) and are never directly referenced by `crux_report` (which reads only a single null-initialized atomic hook pointer), so linker GC drops all error-trace code and TLS state when unused.

### Trace Recording (Trace-On, `--error-traces`)

When `--error-traces` is passed:
1. `sanitize_key` includes `"error-traces"`, separating cache slots, CGU cache keys, NOOP manifests, warm program keys, and link identities between trace-on and trace-off builds.
2. `fast_x64_eligible` returns `false` so `-O0` builds emit instrumented LLVM IR through `lowering`.
3. `src/lowering/expressions.cpp` emits `crux_error_trace_record(kind, fn, file, line, col)` at:
   - Error origin (`kind = 0`): `Expr::Variant` constructing `Type::Result` tag `1` (`err(...)` / `Result.err(...)`).
   - Error propagation (`kind = 1`): `Backend::attempt` (`try`) error branch and `Backend::attempt_new` (`try new`) allocation-failure branch, before `finish_return()`.

### Runtime Storage and Inspection (`runtime/panic.c`)

1. Each OS thread gets a lazily allocated fixed-capacity (64-entry) `CruxErrorTraceRing` via `FlsAlloc` (`_WIN32`) / `pthread_key_create` (POSIX) with thread-exit cleanup, safe across both executables and shared libraries.
2. `crux_error_trace_record` registers `crux_rt_error_trace_print` once on the panic report hook, resets the ring on a fresh error origin (`kind = 0`), and appends chronological `(kind, fn, file, line, col)` frames.
3. On panic (`crux_report`), non-empty traces are printed to `stderr` after the stack trace (`crux-error-trace count=<N>` followed by `  <err|try> <fn> at <file>:<line>:<col>`).
4. Callers and tests can also inspect or clear the current thread's ring via `crux_rt_error_trace_count`, `crux_rt_error_trace_clear`, `crux_rt_error_trace_kind`, `crux_rt_error_trace_line`, `crux_rt_error_trace_col`, `crux_rt_error_trace_fn`, `crux_rt_error_trace_file`, and `crux_rt_error_trace_print`.
