# L4.5 — Incremental Manifest Metadata and Worker Memory Sampling

> Status — implemented. Reviewed at `6b87717eb`.

Design note for **L4.5** ([roadmap](language-simplification-roadmap.md#6-phase-3--parallel-performance), D3.3, depends on L4.1 / [build-identity](build-identity.md)).

## Problem

1. **Unnecessary re-hashing during no-op validation (`src/noop.cpp`):**
   - `check_noop` unconditionally read and BLAKE3-hashed the entry source file (`read_bounded` + `product_digest`) and up to ~14.8 MiB of `<slot>/manifest` on every no-op invocation, even when `stat-index.v1` held clean MAC-verified digests outside the 2-second racily-clean window.
   - `check_noop` also recorded `timings.counters.bytes_hashed += file.size` for every recorded file regardless of whether `StatIndex` answered in $O(1)$ stat with 0 bytes streamed.
2. **Manifest & metadata container churn (`src/build_cache.cpp`):**
   - `next_manifest` and `parse_manifest` allocated per-entry `std::map<Digest, bool>` tree nodes (up to `manifest_retention_ceiling = 100000` nodes), and `format_input_manifest` grew the serialized buffer incrementally without capacity reservation.
3. **No process memory sampling in compiler timings JSON:**
   - `--timings` (`schema_version` `0.2`, `src/noop.cpp`) reported wall times and work counters without process peak RSS or current resident working set across `-j 1`, `-j 4`, and default workers.

*(Note: `src/main.cpp` `metadata.json` / `input-manifest` full-file rewrites remain outside L4.5's file lock while `src/main.cpp` is owned by concurrent lanes; `build_cache.cpp` and `noop.cpp` optimize manifest construction/parsing and no-op validation without changing on-disk authentication or breaking `Timings::json` counter schemas.)*

## Approach

1. **Zero-rehash clean no-op path (`src/build_cache.hpp`, `src/build_cache.cpp`, `src/noop.cpp`):**
   - Added `StatIndex::cached_product_digest` (read-only $O(1)$ stat + `stat_is_clean` lookup without streaming fallback) and `StatIndex::seed_if_clean` (persists clean verified digests for the entry unit into `stat-index.v1`).
   - Updated `check_noop` to validate the entry unit via `cached_product_digest` first, validate other recorded inputs via `StatIndex::product_digest_of(..., &streamed)`, validate `<slot>/manifest` via `StatIndex::product_digest_of`, and accumulate only actual streamed BLAKE3 bytes into `timings.counters.bytes_hashed`.
   - Under `CRUX_INTERNAL_NO_STAT_CACHE=1`, `--verify-incremental`, or files within the 2-second racily-clean window, full streaming BLAKE3 validation runs unchanged (`bytes_hashed == total source bytes`). Any tamper/truncation of `input-manifest`, `<slot>/manifest`, or `stat-index.v1` fails MAC verification cleanly and falls back to rebuild/re-stream.
2. **Reduced allocation & reservation in manifest helpers (`src/build_cache.cpp`):**
   - Replaced `std::map<Digest, bool>` with pre-reserved `std::unordered_set<Digest, DigestHash>` in `next_manifest` and `parse_manifest`, and added capacity pre-reservation in `format_input_manifest`.
3. **OS process memory sampling (`src/noop.hpp`, `src/noop.cpp`):**
   - Added `ProcessMemorySample sample_process_memory()` using `GetProcessMemoryInfo` (`PROCESS_MEMORY_COUNTERS`) on Windows and `getrusage(RUSAGE_SELF)` + `/proc/self/statm` on POSIX.
   - Emits `"memory":{"peak_rss_bytes":...,"working_set_bytes":...}` at the top level of `--timings` JSON (`Timings::json`), preserving the exact `counters` key set checked by `scripts/perf_gate.py`.

## File Map

| File | Role |
| --- | --- |
| `src/build_cache.hpp`, `src/build_cache.cpp` | `StatIndex::cached_product_digest`, `StatIndex::seed_if_clean`, `unordered_set` manifest merging/parsing, buffer pre-reservation |
| `src/noop.hpp`, `src/noop.cpp` | `sample_process_memory()`, top-level `memory` in `Timings::json`, clean zero-rehash no-op validation & exact `bytes_hashed` accounting |
| `tests/test_l4_5_manifest.py`, `CMakeLists.txt` | `l4-5-manifest` CTest: zero-rehash vs bypass measurement, cold/warm/edited+restored artifact parity, corrupt manifest/stat-index rejection, worker memory sampling (`-j 1`, `-j 4`, default) |

## Verification

Observed on Windows Release (`clang++`, 11-module `test_l4_5_manifest.py` fixture, `15071` source bytes):

- **Re-hashed bytes on no-op validation:**
  - Cold build `bytes_hashed`: `46653`
  - No-op with `CRUX_INTERNAL_NO_STAT_CACHE=1`: `15071`
  - Stat-cached no-op (`noop2`) `bytes_hashed`: `0` (clean hit, `milliseconds = {"input_manifest"}`)
- **Artifact parity:** cold `sha256 == warm sha256 == edited-then-restored sha256`, `cgus_reused > 0` on restore, identical runtime exit code `55`.
- **Corruption/tamper rejection:** append, truncate, and flipped-MAC edits on both `input-manifest` and `<slot>/manifest` rejected cleanly with rebuild & subsequent recovery; tampered `stat-index.v1` rejected cleanly via MAC and fell back to full `15071`-byte stream.
- **Process peak memory & working set (`--timings` JSON, bytes):**
  - `-j 1`: cold `peak_rss_bytes = 13340672` (`working_set_bytes = 13340672`), warm `peak_rss_bytes = 8417280` (`working_set_bytes = 8417280`)
  - `-j 4`: cold `peak_rss_bytes = 14413824` (`working_set_bytes = 14413824`), warm `peak_rss_bytes = 12980224` (`working_set_bytes = 12980224`)
  - default workers: cold `peak_rss_bytes = 15577088` (`working_set_bytes = 15577088`), warm `peak_rss_bytes = 14585856` (`working_set_bytes = 14585856`)
