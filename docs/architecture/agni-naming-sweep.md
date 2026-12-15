# L6.6 — Agni Naming Sweep and Legacy Crux Aliases

> Status — implemented. Reviewed at `5728c2426`.

## Summary

Agni is the canonical name across user-visible binaries, CLI help and diagnostics, JSON reports and schemas, environment variables, cache/state directories, formatter configuration, and LSP methods/settings. Legacy Crux spellings are preserved as documented backwards-compatible aliases and covered by regression tests in [tests/test_agni_migration.py](../../tests/test_agni_migration.py).

## Canonical Agni Surface

| Surface | Canonical (`Agni`) | Legacy Alias (`Crux`) | Notes |
|---|---|---|---|
| Binaries | `agni`, `agnic` | `crux`, `cruxc` | CMake builds `agni`/`agnic` as primary targets and publishes `crux`/`cruxc` copies. Legacy invocations emit a deprecation warning when `stderr` is a TTY or `AGNI_DEPRECATION_WARNINGS=always` (suppressed by `AGNI_NO_DEPRECATION_WARNINGS=1`, `-q`, or `--format json`). |
| Manifest & Lock | `agni.toml`, `agni.lock` | `crux.toml`, `crux.lock` | `agni new` creates `agni.toml` and `agni.lock`. Having both manifests in one directory is rejected (`PKG0001`). `agni migrate` upgrades legacy projects. |
| Project State & Build Dir | `.agni/`, `.agni/build`, `.agni/compiler` | `.crux/`, `.crux/build`, `.crux/compiler` | Standalone `agnic` defaults to `.agni/compiler`, `.agni/build`, `.<out>.agni-lock`, and `.<out>.agni-staged-*`; `cruxc` keeps `.crux/*` for legacy scripts. |
| Global Caches | `<CACHE>/agni/std-cache`, `<CACHE>/agni/git`, `<CACHE>/agni/cache-key`, `agni-daemon-*` | `CRUX_STD_CACHE`, `CRUX_HOME` | `<CACHE>` is `%LOCALAPPDATA%` on Windows, `$XDG_CACHE_HOME` or `$HOME/.cache` on POSIX. |
| Formatter Config & Temp | `agni-fmt.toml`, `.agni-fmt-*` | `crux-fmt.toml`, `.crux-fmt-*` | `agni-fmt.toml` is searched before `crux-fmt.toml` in each ancestor directory. |
| JSON Reports & Schemas | `"component": "agni"` / `"agnic"`, `urn:agni:diagnostics:1.0`, `urn:agni:diagnostics:1.2` | `"component": "crux"` / `"cruxc"` (when invoked via `crux`/`cruxc`) | Updated in [docs/diagnostics.schema.json](../diagnostics.schema.json), [docs/diagnostics-1.2.schema.json](../diagnostics-1.2.schema.json), `src/project_main.cpp`, `src/format_main.cpp`, and `src/main.cpp`. |
| LSP Identity & Protocol | `serverInfo.name = "agni-lsp"`, `source = "agni"`, `agni/stats`, `agni/dumpAnalysis`, `agni.target`, `agni.testing`, `agni.inlayHints.*`, `agni.prewarm`, `agni.semanticTokenCap` | `crux-lsp`, `source = "crux"`, `crux/stats`, `crux/dumpAnalysis`, `crux.target`, `crux.testing`, `crux.inlayHints.*`, `crux.prewarm`, `crux.semanticTokenCap` | `agni.*` options take precedence over `crux.*` options when both are supplied. |
| Doc & Lint Tags | ```` ```agni ````, `// agni:allow` | ```` ```crux ````, `// crux:allow` | Both code-fence info tags and lint suppression comments are accepted. |
| CMake Build Settings | `AGNI_LLVM_VERSION`, `AGNI_CLANG`, `AGNI_HOST_INCLUDE`, `AGNI_HOST_LIB`, `AGNI_LLD`, `AGNI_VENDOR_STAGE`, `AGNI_SANITIZE`, `AGNI_SANITIZE_THREAD`, `AGNI_FUZZ` | `CRUX_*` (plus `COVAL_*` / `CAIRN_*`) | Canonical `AGNI_*` values map to the internal CMake cache variables at configure time when `CRUX_*` is unset. |

## Environment Variables (`AGNI_*` Canonical, `CRUX_*` Legacy Fallback)

Every user-facing environment variable resolves `AGNI_<SUFFIX>` first and falls back to `CRUX_<SUFFIX>` when unset:

- `AGNI_BACKEND` (`CRUX_BACKEND`)
- `AGNI_BUILD_DIR` (`CRUX_BUILD_DIR`)
- `AGNI_CACHE_DIR` (`CRUX_CACHE_DIR`)
- `AGNI_COLOR` (`CRUX_COLOR`)
- `AGNI_COMPILER` (`CRUX_COMPILER`)
- `AGNI_DAEMON` (`CRUX_DAEMON`)
- `AGNI_DAEMON_ID` (`CRUX_DAEMON_ID`)
- `AGNI_DAEMON_IDLE_SECS` (`CRUX_DAEMON_IDLE_SECS`)
- `AGNI_DAEMON_MAX_RSS_MIB` (`CRUX_DAEMON_MAX_RSS_MIB`)
- `AGNI_DAEMON_MAX_WORKERS` (`CRUX_DAEMON_MAX_WORKERS`)
- `AGNI_DAEMON_SOCKET` (`CRUX_DAEMON_SOCKET`)
- `AGNI_DEPRECATION_WARNINGS` (`CRUX_DEPRECATION_WARNINGS`)
- `AGNI_DEV_SHARED_DEPS` (`CRUX_DEV_SHARED_DEPS`)
- `AGNI_DIAGNOSTIC_STYLE` (`CRUX_DIAGNOSTIC_STYLE`)
- `AGNI_FMT_ENGINE` (`CRUX_FMT_ENGINE`)
- `AGNI_FRONTEND_THREADS` (`CRUX_FRONTEND_THREADS`)
- `AGNI_GIT` (`CRUX_GIT`)
- `AGNI_HOME` (`CRUX_HOME`)
- `AGNI_JOBS` (`CRUX_JOBS`)
- `AGNI_LIBCLANG` (`CRUX_LIBCLANG`)
- `AGNI_MAX_GLOBAL_JOBS` (`CRUX_MAX_GLOBAL_JOBS`)
- `AGNI_NO_DEPRECATION_WARNINGS` (`CRUX_NO_DEPRECATION_WARNINGS`)
- `AGNI_NO_INCREMENTAL` (`CRUX_NO_INCREMENTAL`)
- `AGNI_PRIORITY` (`CRUX_PRIORITY`)
- `AGNI_PROGRESS` (`CRUX_PROGRESS`)
- `AGNI_STD_CACHE` (`CRUX_STD_CACHE`)
- `AGNI_STD_CACHE_MAX_MIB` (`CRUX_STD_CACHE_MAX_MIB`)
- `AGNI_STD_SNAPSHOT` (`CRUX_STD_SNAPSHOT`)
- `AGNI_VERIFY_INCREMENTAL` (`CRUX_VERIFY_INCREMENTAL`)

## Migration Notes (Crux → Agni)

1. Replace `crux` / `cruxc` invocations in scripts and CI with `agni` / `agnic`.
2. Run `agni migrate --dry-run` then `agni migrate` inside existing projects to move `crux.toml` → `agni.toml`, `crux.lock` → `agni.lock`, `.crux/` → `.agni/`, and `.gitignore` entries `/.crux/` → `/.agni/`.
3. Rename `crux-fmt.toml` to `agni-fmt.toml`.
4. Replace `CRUX_*` environment variables with `AGNI_*` (in particular `AGNI_GIT`, `AGNI_HOME`, `AGNI_CACHE_DIR`, `AGNI_BUILD_DIR`, `AGNI_STD_CACHE`, `AGNI_DAEMON*`, `AGNI_VERIFY_INCREMENTAL`, `AGNI_NO_INCREMENTAL`).
5. Update LSP clients/settings to `agni.*` and custom test RPCs to `agni/stats` and `agni/dumpAnalysis`.

## Non-Goals / Deferred Out-of-Lane Items

- Internal C++ `namespace crux`, `CRUX_INTERNAL_*` test hooks, internal cache-record magic headers, and C runtime ABI symbols (`crux_panic`, `crux_allocate`, `crux_rt_*`, `crux_math_*`) remain unchanged to avoid churn and ABI breaks.
- Install tree subpaths (`lib/crux/vendor`, `share/crux/debug`, `share/licenses/crux`) and editor TextMate language IDs (`crux` / ```` ```crux ```` hover fences) remain unchanged until coordinated editor/manual updates.
- `docs/manual/` headings (`01-tour.md`, `02-toolchain.md`, `13-diagnostics.md`) and `src/diagnostic_chapters.inc` / `src/diagnostic_index.inc` stay synchronized and out of Phase 1 L6.6 scope.
- `docs/migration/language.md` is owned separately in Phase 1 (L11.1).
