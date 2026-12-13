# L0.4-daemon — Bounded Daemon Parsed-AST Codec

> Status — implemented. Reviewed at `ede8f7fd7`.

## Motivation and Baseline

When the retired second frontend (`frontend_cx::ast::Arena`) was removed in L0.4, per-module daemon caching in [src/daemon_cache.cpp](../../src/daemon_cache.cpp) fell back to caching validated source text and line indexes only (`daemon_lookup_module_source` / `daemon_store_module_source`). Whenever `WarmProgramCache` misses (for instance when checking a different entry point importing unchanged modules, toggling build flags, or editing one shared dependency), `load_modules` still re-lexed and re-parsed unchanged source files.

Measured baseline on Windows x64 (`clynxc check --timings`, 3 imported modules with 200 structs + 200 functions each, `CLYNX_DAEMON=1`):
- Cold request (`main.cx`): `load_modules = 5.0534 ms` (`load_modules.prefetch = 4.1737 ms`), `total_ms = 16.4983 ms`, daemon RSS `29 MiB`.
- Warm `WarmProgramCache` miss (`main2.cx` importing unchanged `m1`/`m2`/`m3`): `daemon_program_hit = 0`, `load_modules = 3.4470 ms` (`load_modules.prefetch = 2.7989 ms`) spent re-lexing and re-parsing unchanged imports despite `source_cached == true`.

## Wire Format and Security Bounds

`src/ast_codec.{hpp,cpp}` encodes a freshly parsed `crux::Module` directly into a compact, self-contained binary blob (`CLXA01\0\0`, version `1`) with zero raw pointers:

- **Header (`52` bytes LE)**:
  - `[0..7]`: magic `CLXA01\0\0`
  - `[8..11]`: `version = 1`
  - `[12..15]`: `flags = 0`
  - `[16..19]`: `payload_bytes` (`<= 32 MiB`)
  - `[20..51]`: constant-time domain-separated BLAKE3 checksum (`clynx-ast-codec-blake3-v1\n`) over `[0..19] || payload`
- **Payload**: deduplicated UTF-8 string table followed by the `Module` AST (`functions`, `constants`, `aliases`, `imports`, `structures`, `enumerations`, `globals`, `interfaces`, `conformances`, `associated_definitions`, `explicit_owner_args`, `static_asserts`, `embeds`, `condition_blocks`). Internal raw AST pointer fixups (`Module::embeds`, `Module::condition_blocks`) encode traversal node indices and are range-checked against decoded `Expr`/`Stmt`/`MatchArm` tables.
- **Decoding safety invariants**:
  - Header length and BLAKE3 checksum are verified before any payload byte is read or allocated.
  - Hard caps enforced on both encode and decode: `ast_codec_max_bytes = 32 MiB`, `ast_codec_max_nodes = 2,000,000`, `ast_codec_max_strings = 1 MiB` entries, `ast_codec_max_string_bytes = 16 MiB`, `ast_codec_max_vec_items = 256 Ki`, and `ast_codec_max_depth = 512`.
  - Every vector/string `.resize()`/`.reserve()` validates `count <= min(cap, remaining() / min_bytes_per_item)` beforehand, checks enum/bool ranges, validates source `Span`s against `source_size`, decodes into a fresh `Module` backed by its own `AstArena`, and rejects trailing bytes.

## Daemon Cache Integration and Freshness

[src/daemon_cache.hpp](../../src/daemon_cache.hpp) and [src/daemon_cache.cpp](../../src/daemon_cache.cpp) extend `CachedModuleSource` (under the shared 512-entry / 256 MiB `DaemonLru`) with `encoded_ast` plus `daemon_lookup_module_ast`, `daemon_store_module_ast`, `daemon_decode_module_ast`, and `daemon_ast_reuse_count()`. Cache entries are invalidated on any stat change, racily-clean content mismatch, or size change, and any codec decode error returns `false` cleanly so callers fall back to fresh parsing without crash or UB.

Part 2 will wire `daemon_lookup_module_ast` / `daemon_store_module_ast` at the two module-load call sites in `src/modules.cpp` once Lane 2 merges `L5.1b`.

## Verification

Registered CTest `l0-4-daemon-ast` ([tests/test_l0_4_daemon_ast.py](../../tests/test_l0_4_daemon_ast.py) + `crux-ast-codec-tests`) verifies field-by-field structural parity vs `parse()`, rejection of malformed/truncated/checksum-tampered/oversized/deeply-nested records, daemon AST cache hit/invalidation/corruption fallback, and warm baseline measurement.
