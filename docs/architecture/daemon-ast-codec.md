# L0.4-daemon — Bounded Daemon Parsed-AST Codec

> Status — implemented. Reviewed at `ede8f7fd7`.

The [current session](../../src/driver/ModuleSession.cpp) selects parsed-AST reuse for [prefetch](../../src/modules/Prefetch.cpp), [serial loads](../../src/modules/OpenUnit.cpp) and [export lookups](../../src/modules/Exports.cpp). Links to retired files below refer to the reviewed revision.

## Motivation and Baseline

When the retired second frontend (`frontend_cx::ast::Arena`) was removed in L0.4, per-module daemon caching in [src/daemon_cache.cpp](https://github.com/willramanand/agni/blob/ede8f7fd781a71438adfb17af179ea617b6dff10/src/daemon_cache.cpp) fell back to caching validated source text and line indexes only (`daemon_lookup_module_source` / `daemon_store_module_source`). Whenever `WarmProgramCache` misses (for instance when checking a different entry point importing unchanged modules, toggling build flags, or editing one shared dependency), `load_modules` still re-lexed and re-parsed unchanged source files.

Measured baseline on Windows x64 (`agnic check --timings`, 3 imported modules with 200 structs + 200 functions each, `AGNI_DAEMON=1`):
- Cold request (`main.agni`): `load_modules = 5.0534 ms` (`load_modules.prefetch = 4.1737 ms`), `total_ms = 16.4983 ms`, daemon RSS `29 MiB`.
- Warm `WarmProgramCache` miss (`main2.agni` importing unchanged `m1`/`m2`/`m3`): `daemon_program_hit = 0`, `load_modules = 3.4470 ms` (`load_modules.prefetch = 2.7989 ms`) spent re-lexing and re-parsing unchanged imports despite `source_cached == true`.

## Wire Format and Security Bounds

`src/ast_codec.{hpp,cpp}` encodes a freshly parsed `crux::Module` directly into a compact, self-contained binary blob (`CLXA01\0\0`, version `1`) with zero raw pointers:

- **Header (`52` bytes LE)**:
  - `[0..7]`: magic `CLXA01\0\0`
  - `[8..11]`: `version = 1`
  - `[12..15]`: `flags = 0`
  - `[16..19]`: `payload_bytes` (`<= 32 MiB`)
  - `[20..51]`: constant-time domain-separated BLAKE3 checksum (`agni-ast-codec-blake3-v1\n`) over `[0..19] || payload`
- **Payload**: deduplicated UTF-8 string table followed by the `Module` AST (`functions`, `constants`, `aliases`, `imports`, `structures`, `enumerations`, `globals`, `interfaces`, `conformances`, `associated_definitions`, `explicit_owner_args`, `static_asserts`, `embeds`, `condition_blocks`). Internal raw AST pointer fixups (`Module::embeds`, `Module::condition_blocks`) encode traversal node indices and are range-checked against decoded `Expr`/`Stmt`/`MatchArm` tables.
- **Decoding safety invariants**:
  - Header length and BLAKE3 checksum are verified before any payload byte is read or allocated.
  - Hard caps enforced on both encode and decode: `ast_codec_max_bytes = 32 MiB`, `ast_codec_max_nodes = 2,000,000`, `ast_codec_max_strings = 1 MiB` entries, `ast_codec_max_string_bytes = 16 MiB`, `ast_codec_max_vec_items = 256 Ki`, and `ast_codec_max_depth = 512`.
  - Every vector/string `.resize()`/`.reserve()` validates `count <= min(cap, remaining() / min_bytes_per_item)` beforehand, checks enum/bool ranges, validates source `Span`s against `source_size`, decodes into a fresh `Module` backed by its own `AstArena`, and rejects trailing bytes.

## Daemon Cache Integration and Freshness

[src/daemon_cache.hpp](https://github.com/willramanand/agni/blob/ede8f7fd781a71438adfb17af179ea617b6dff10/src/daemon_cache.hpp) and [src/daemon_cache.cpp](https://github.com/willramanand/agni/blob/ede8f7fd781a71438adfb17af179ea617b6dff10/src/daemon_cache.cpp) extend `CachedModuleSource` (under the shared 512-entry / 256 MiB `DaemonLru`) with `encoded_ast`, `skip_spans`, and `daemon_lookup_module_ast`, `daemon_store_module_ast`, `daemon_decode_module_ast`, plus atomic reuse/miss/corrupt-fallback counters (`daemon_ast_reuse_count()`, `daemon_ast_miss_count()`, `daemon_ast_corrupt_fallback_count()`).

[src/modules.cpp](https://github.com/willramanand/agni/blob/ede8f7fd781a71438adfb17af179ea617b6dff10/src/modules.cpp) wires parsed-AST reuse at both module load sites (`PrefetchPool::fetch` and serial `Loader::open` when no in-memory editor overlay is active):
1. Look up `ModuleAstLookup` via `daemon_lookup_module_ast`. Inside the 2-second racily-clean window, exact source bytes are verified against `cached.source_text`, evicting stale entries on size or content change.
2. Verify `same_skip_spans(cached.skip_spans, wanted_skips)` so lazy-body summaries stay consistent with unparsed body spans.
3. Decode a fresh `Module` (and private `AstArena`) via `daemon_decode_module_ast`, skipping `lex_and_parse` completely while keeping `select_target` independent per build target/feature set.
4. On cache miss, `skip_spans` mismatch, or decode failure (malformed/truncated record fallback), fall back cleanly to `lex_and_parse` and store validated error/warning-free modules back via `daemon_store_module_ast`.

Measured warm `WarmProgramCache`-miss E2E timings in [tests/test_l0_4_daemon_ast.py](../../tests/integration/test_codegen_and_daemon.py) (2 imported modules of 100 structs + 100 fns each, `AGNI_DAEMON=1`):
- Baseline before `modules.cpp` AST reuse (Part 1): `cold_load_ms = 3.4164 ms`, `warm_miss_prefetch_ms = 1.6435 ms`.
- After `modules.cpp` AST reuse (Part 2): `cold_load_ms = 3.7299 ms`, `warm_ast_load_ms = 1.3016 ms`, `warm_ast_prefetch_ms = 0.8953 ms`.

## Verification

Registered CTest `l0-4-daemon-ast` ([tests/test_l0_4_daemon_ast.py](../../tests/integration/test_codegen_and_daemon.py) + `crux-ast-codec-tests`) verifies:
- Field-by-field structural parity vs `parse()`, rejection of malformed/truncated/checksum-tampered/oversized/deeply-nested codec records, and `DaemonCache` lifecycle unit tests.
- End-to-end live `agni` daemon AST store/reuse in both `PrefetchPool` and `-j 1` `open()` (with `daemon_program_hit == 0` and exact diagnostic JSON parity vs `AGNI_DAEMON=off`).
- Live edit invalidation (re-parsing clean and broken edits cleanly) and live truncated/corrupt cache-entry fallback via `AGNI_DAEMON_AST_FAULT`.
