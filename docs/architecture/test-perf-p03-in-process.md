# Test-Perf P03 — In-Process Compiler Test Sessions

> Status — implemented. Reviewed at `5511ae998`.

## Purpose

Allow qualified semantic and borrow-check fixtures to run directly against the
production frontend pipeline without paying repeated executable startup or LLVM
loading overhead, while keeping end-to-end CLI and crash boundaries intact.

## Components

- `tests/support/CompilerTestSession.hpp` and `tests/support/CompilerTestSession.cpp`:
  frontend-only (`agni_frontend`, zero LLVM) test session defining
  `CompilerFixture`, `TestRequest`, `OwnedDiagnostic`, `SessionAudit`,
  `CaseObservation`, and `CompilerTestSession`.
- Every invocation constructs fresh `Source` and `Program` owners, binds
  `CancellationScope`, runs production `Lex` / `Parse` / `Check` /
  `TryCheckBorrows`, copies owned diagnostics out before teardown, and audits
  thread-local bailout and cancellation cleanup via `SessionAudit`.
- `tests/support/CompilerTestSessionTests.cpp`: exercises valid/invalid stages,
  target switching (`windows-x64`, `linux-x64`, `macos-arm64`), and A-B-A
  isolation across error, cancellation, invalid UTF-8, and unknown-target runs.

## Verification and Rollback

Verified by `agni-test-session-tests` and `tests/test_tp03_in_process.py`
(differential parity against `agni check --no-daemon --format json`). Rollback:
dispatch semantic fixtures via subprocess CLI instead of `CompilerTestSession`.
