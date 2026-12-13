# L6.6 — Clynx Naming Sweep and Legacy Crux Aliases

> Status — implemented. Reviewed at `5728c2426`.

## Summary

Clynx is the canonical name across user-visible binaries, CLI help and diagnostics, JSON reports and schemas, environment variables, cache/state directories, formatter configuration, and LSP methods/settings. Legacy Crux spellings are preserved as documented backwards-compatible aliases and covered by regression tests in [tests/test_clynx_migration.py](../../tests/test_clynx_migration.py).

## Canonical Clynx Surface

| Surface | Canonical (`Clynx`) | Legacy Alias (`Crux`) | Notes |
|---|---|---|---|
| Binaries | `clynx`, `clynxc` | `crux`, `cruxc` | CMake builds `clynx`/`clynxc` as primary targets and publishes `crux`/`cruxc` copies. Legacy invocations emit a deprecation warning when `stderr` is a TTY or `CLYNX_DEPRECATION_WARNINGS=always` (suppressed by `CLYNX_NO_DEPRECATION_WARNINGS=1`, `-q`, or `--format json`). |
| Manifest & Lock | `clynx.toml`, `clynx.lock` | `crux.toml`, `crux.lock` | `clynx new` creates `clynx.toml` and `clynx.lock`. Having both manifests in one directory is rejected (`PKG0001`). `clynx migrate` upgrades legacy projects. |
| Project State & Build Dir | `.clynx/`, `.clynx/build`, `.clynx/compiler` | `.crux/`, `.crux/build`, `.crux/compiler` | Standalone `clynxc` defaults to `.clynx/compiler`, `.clynx/build`, `.<out>.clynx-lock`, and `.<out>.clynx-staged-*`; `cruxc` keeps `.crux/*` for legacy scripts. |
| Global Caches | `<CACHE>/clynx/std-cache`, `<CACHE>/clynx/git`, `<CACHE>/clynx/cache-key`, `clynx-daemon-*` | `CRUX_STD_CACHE`, `CRUX_HOME` | `<CACHE>` is `%LOCALAPPDATA%` on Windows, `$XDG_CACHE_HOME` or `$HOME/.cache` on POSIX. |
| Formatter Config & Temp | `clynx-fmt.toml`, `.clynx-fmt-*` | `crux-fmt.toml`, `.crux-fmt-*` | `clynx-fmt.toml` is searched before `crux-fmt.toml` in each ancestor directory. |
| JSON Reports & Schemas | `"component": "clynx"` / `"clynxc"`, `urn:clynx:diagnostics:1.0`, `urn:clynx:diagnostics:1.2` | `"component": "crux"` / `"cruxc"` (when invoked via `crux`/`cruxc`) | Updated in [docs/diagnostics.schema.json](../diagnostics.schema.json), [docs/diagnostics-1.2.schema.json](../diagnostics-1.2.schema.json), `src/project_main.cpp`, `src/format_main.cpp`, and `src/main.cpp`. |
| LSP Identity & Protocol | `serverInfo.name = "clynx-lsp"`, `source = "clynx"`, `clynx/stats`, `clynx/dumpAnalysis`, `clynx.target`, `clynx.testing`, `clynx.inlayHints.*`, `clynx.prewarm`, `clynx.semanticTokenCap` | `crux-lsp`, `source = "crux"`, `crux/stats`, `crux/dumpAnalysis`, `crux.target`, `crux.testing`, `crux.inlayHints.*`, `crux.prewarm`, `crux.semanticTokenCap` | `clynx.*` options take precedence over `crux.*` options when both are supplied. |
| Doc & Lint Tags | ```` ```clynx ````, `// clynx:allow` | ```` ```crux ````, `// crux:allow` | Both code-fence info tags and lint suppression comments are accepted. |
| CMake Build Settings | `CLYNX_LLVM_VERSION`, `CLYNX_CLANG`, `CLYNX_HOST_INCLUDE`, `CLYNX_HOST_LIB`, `CLYNX_LLD`, `CLYNX_VENDOR_STAGE`, `CLYNX_SANITIZE`, `CLYNX_SANITIZE_THREAD`, `CLYNX_FUZZ` | `CRUX_*` (plus `COVAL_*` / `CAIRN_*`) | Canonical `CLYNX_*` values map to the internal CMake cache variables at configure time when `CRUX_*` is unset. |

## Environment Variables (`CLYNX_*` Canonical, `CRUX_*` Legacy Fallback)

Every user-facing environment variable resolves `CLYNX_<SUFFIX>` first and falls back to `CRUX_<SUFFIX>` when unset:

- `CLYNX_BACKEND` (`CRUX_BACKEND`)
- `CLYNX_BUILD_DIR` (`CRUX_BUILD_DIR`)
- `CLYNX_CACHE_DIR` (`CRUX_CACHE_DIR`)
- `CLYNX_COLOR` (`CRUX_COLOR`)
- `CLYNX_COMPILER` (`CRUX_COMPILER`)
- `CLYNX_DAEMON` (`CRUX_DAEMON`)
- `CLYNX_DAEMON_ID` (`CRUX_DAEMON_ID`)
- `CLYNX_DAEMON_IDLE_SECS` (`CRUX_DAEMON_IDLE_SECS`)
- `CLYNX_DAEMON_MAX_RSS_MIB` (`CRUX_DAEMON_MAX_RSS_MIB`)
- `CLYNX_DAEMON_MAX_WORKERS` (`CRUX_DAEMON_MAX_WORKERS`)
- `CLYNX_DAEMON_SOCKET` (`CRUX_DAEMON_SOCKET`)
- `CLYNX_DEPRECATION_WARNINGS` (`CRUX_DEPRECATION_WARNINGS`)
- `CLYNX_DEV_SHARED_DEPS` (`CRUX_DEV_SHARED_DEPS`)
- `CLYNX_DIAGNOSTIC_STYLE` (`CRUX_DIAGNOSTIC_STYLE`)
- `CLYNX_FMT_ENGINE` (`CRUX_FMT_ENGINE`)
- `CLYNX_FRONTEND_THREADS` (`CRUX_FRONTEND_THREADS`)
- `CLYNX_GIT` (`CRUX_GIT`)
- `CLYNX_HOME` (`CRUX_HOME`)
- `CLYNX_JOBS` (`CRUX_JOBS`)
- `CLYNX_LIBCLANG` (`CRUX_LIBCLANG`)
- `CLYNX_MAX_GLOBAL_JOBS` (`CRUX_MAX_GLOBAL_JOBS`)
- `CLYNX_NO_DEPRECATION_WARNINGS` (`CRUX_NO_DEPRECATION_WARNINGS`)
- `CLYNX_NO_INCREMENTAL` (`CRUX_NO_INCREMENTAL`)
- `CLYNX_PRIORITY` (`CRUX_PRIORITY`)
- `CLYNX_PROGRESS` (`CRUX_PROGRESS`)
- `CLYNX_STD_CACHE` (`CRUX_STD_CACHE`)
- `CLYNX_STD_CACHE_MAX_MIB` (`CRUX_STD_CACHE_MAX_MIB`)
- `CLYNX_STD_SNAPSHOT` (`CRUX_STD_SNAPSHOT`)
- `CLYNX_VERIFY_INCREMENTAL` (`CRUX_VERIFY_INCREMENTAL`)

## Migration Notes (Crux → Clynx)

1. Replace `crux` / `cruxc` invocations in scripts and CI with `clynx` / `clynxc`.
2. Run `clynx migrate --dry-run` then `clynx migrate` inside existing projects to move `crux.toml` → `clynx.toml`, `crux.lock` → `clynx.lock`, `.crux/` → `.clynx/`, and `.gitignore` entries `/.crux/` → `/.clynx/`.
3. Rename `crux-fmt.toml` to `clynx-fmt.toml`.
4. Replace `CRUX_*` environment variables with `CLYNX_*` (in particular `CLYNX_GIT`, `CLYNX_HOME`, `CLYNX_CACHE_DIR`, `CLYNX_BUILD_DIR`, `CLYNX_STD_CACHE`, `CLYNX_DAEMON*`, `CLYNX_VERIFY_INCREMENTAL`, `CLYNX_NO_INCREMENTAL`).
5. Update LSP clients/settings to `clynx.*` and custom test RPCs to `clynx/stats` and `clynx/dumpAnalysis`.

## Non-Goals / Deferred Out-of-Lane Items

- Internal C++ `namespace crux`, `CRUX_INTERNAL_*` test hooks, internal cache-record magic headers, and C runtime ABI symbols (`crux_panic`, `crux_allocate`, `crux_rt_*`, `crux_math_*`) remain unchanged to avoid churn and ABI breaks.
- Install tree subpaths (`lib/crux/vendor`, `share/crux/debug`, `share/licenses/crux`) and editor TextMate language IDs (`crux` / ```` ```crux ```` hover fences) remain unchanged until coordinated editor/manual updates.
- `docs/manual/` headings (`01-tour.md`, `02-toolchain.md`, `13-diagnostics.md`) and `src/diagnostic_chapters.inc` / `src/diagnostic_index.inc` stay synchronized and out of Phase 1 L6.6 scope.
- `docs/migration/language.md` is owned separately in Phase 1 (L11.1).
