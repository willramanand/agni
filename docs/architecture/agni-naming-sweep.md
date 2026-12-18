# Agni names and installation paths

> Status — implemented. Reviewed at `dbf72df49`.

The L6.6 transition introduced the Agni names in revisions `e98127ba4` and
`e16da0495`. Its temporary aliases were part of that historical rollout.
Use this reference for the single-executable distribution and the
[migration checklist](../migration/language.md#update-the-installation-and-project-files)
for existing projects.

## Installed files

| Path relative to the installation root | Purpose |
|---|---|
| `bin/agni` or `bin/agni.exe` | Compiler, project commands, formatter and language server |
| `share/agni/stdlib/std/` | Matching Agni standard library sources |
| `lib/agni/vendor/` | Staged native dependency archives and metadata |
| `share/agni/debug/` | Debugger support files |
| `share/licenses/agni/` | License and notice files |

Use the `agni` build target. A native bootstrap compiler and the static formatter
archive are build inputs. Install the complete release tree and put its `bin`
directory on `PATH`. The application should launch `agni lsp` for editor support.
Build scripts can call `agni check FILE.agni` directly or use `agni check` in
the package directory.

## Project files

| Name | Role |
|---|---|
| `agni.toml` | Manifest for a package or workspace |
| `agni.lock` | Selected dependency versions and checksums |
| `*.agni` | Source files, including `src/main.agni` and `src/lib.agni` |
| `agni-fmt.toml` | Formatter settings discovered from the logical source path |
| `.agni/build/` | Default generated outputs |
| `.agni/compiler/` | Default compiler cache |
| `.agni/cimport/` | Cached C bindings |

Keep the manifest, lockfile and shared formatting settings in version control.
Ignore generated state. Preserve exclusions for old generated directories
until those directories are gone. Keep the `agni` language identifier in
documentation fences and editor settings.

## Command settings

Use `agni help` or `agni help TOPIC` to inspect the installed version.
Run `agni ui` for the [interactive menu](../manual/02-toolchain.md#terminal-menu).

| Area | Environment settings | Reference |
|---|---|---|
| Output | `AGNI_COLOR`, `AGNI_PROGRESS`, `AGNI_DIAGNOSTIC_STYLE`, `AGNI_PRIORITY` | `agni help output` |
| Build directory | `AGNI_BUILD_DIR` | `agni help projects` |
| Compilation | `AGNI_BACKEND`, `AGNI_DAEMON` | `agni help codegen` and `agni help cache` |
| Cache policy | `AGNI_CACHE_DIR`, `AGNI_NO_INCREMENTAL`, `AGNI_VERIFY_INCREMENTAL`, `AGNI_DEV_SHARED_DEPS` | `agni help cache` |
| Standard library | `AGNI_STD_CACHE`, `AGNI_STD_SNAPSHOT` | [Migration guide](../migration/language.md) |
| Formatter comparisons | `AGNI_FMT_ENGINE` set to `agni` or `cxx` | [Source formatting](../manual/02-toolchain.md#agni-fmt) |
| Installation | `AGNI_INSTALL_DIR`, `AGNI_VERSION`, `AGNI_BIN_DIR` for POSIX symlinks | [Install Agni](https://agnilang.org/install) |

A command's explicit color setting takes precedence over the environment.
In automatic mode, a nonempty `NO_COLOR` disables styling. JSON stays uncolored.
Use `agni capabilities --format json` to obtain command and feature records.
Keep diagnostic report versions separate from the capabilities schema.

Internal runtime ABI symbols, historical paths and third-party identifiers have
their own compatibility requirements. Review them independently when updating a
consumer. A name used in an older decision record does not imply a supported CLI alias.
