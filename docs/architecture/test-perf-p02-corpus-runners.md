# Test-Perf P02 — Compile-Once Corpus Runners

> Status — implemented. Reviewed at `3886a422c`.

## Purpose

Eliminate ~250+ redundant per-file Agni compilations in `fmt-lexer` and
`fmt-layout` and redundant default C++ invocations in `fmt-render` while
preserving independent differential oracles, raw-byte fidelity, and
`@build::embed` coverage.

## Design

- `scripts/test_perf/batch_codec.py`: versioned length-delimited binary batch
  transport (`AGFB` v1 requests, `AGFR` v1 responses) preserving NUL, BOM,
  CRLF, malformed UTF-8, and empty payloads with overflow-safe bounds, 64-case /
  8 MiB chunking, oversized single-case routing, and duplicate/unknown ID
  rejection.
- `tests/test_fmt.py`:
  - Compiles one Agni batch driver for lexer (`BATCH_LEX_DRIVER`) and one for
    layout (`BATCH_LAYOUT_DRIVER`). Drivers compute raw piece/error or
    role/split/end outputs without access to C++ expectations; Python verifies
    every case against `fmt_lex_probe`.
  - Retains a deterministic `@build::embed` control subset (`EMBED_CONTROL_COUNT`)
    and `CAP_CASES` on the original per-file path.
  - Isolates mid-batch driver crashes to per-case clean executions so failures
    never mask siblings.
  - Reuses the first default C++ output inside `check_render` via
    `differ_with_want`.

## Verification and Rollback

Verified by `tests/test_tp02_corpus_runners.py` and live `fmt-lexer` /
`fmt-layout` / `fmt-render` CTest runs. Rollback: pass `--legacy` or set
`AGNI_FMT_LEGACY=1` to run every file through the original per-file
`@build::embed` path.
