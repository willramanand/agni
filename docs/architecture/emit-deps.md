# Depfile Emission (`--emit-deps`, `L1.4`)

> Status — implemented. Reviewed at `d73564b56`.

## Overview

The standalone `agni` compiler accepts `--emit-deps <path>` (and `--emit-deps=<path>`) on `check`, `build`, and `run` to
write a Makefile / Ninja `.d` dependency file describing the build target and every opened input
file, synchronized with the no-op input manifest (`src/noop.hpp`, `src/noop.cpp`, `src/main.cpp`).

## Dependency Closure & Format

- **Helper (`format_depfile` in `src/noop.cpp`)**:
  - Formats `<escaped-target>: \\\n  <escaped-dep1> \\\n  <escaped-dep2>\n`, deduplicating paths
    in first-seen order.
  - Escapes spaces, tabs, `#` (doubling preceding backslashes so Make/Ninja retain literal Windows
    backslashes before spaces), `$` (`$$`), and non-drive `:` in the target (`\:` while leaving
    Windows drive prefixes such as `C:\` unescaped, matching `clang -MD`).
- **Safety checks**:
  - `protects_input(emit_deps_path)` and `same_path(output, emit_deps_path)` refuse depfiles that
    would overwrite an input source, package entry, embedded file, or the build output (`E0005`).
  - `NoopRequest::emit_deps_path` is checked alongside `timings_path` in `check_noop` so
    conflicting destinations fall through to the slow-path `E0005` refusal without entering the
    no-op context key.
- **Paths covered**:
  - **Full `build` / `run` / `--emit-obj`**: root module, all imported user & shipped `std` module
    sources, `@build::embed*` inputs, vendored C inputs/archives (excluding generated
    `.THIRD_PARTY_NOTICES.txt` output), dev-deps runtime inputs, `--source-plan`, `--test-modules`,
    and `--link-archive` paths.
  - **Input-manifest no-op hits**: `check_noop` returns `NoopHit::dep_inputs` directly from the
    verified manifest record (`recorded->files`, `--source-plan`, `--link-archive`) so unchanged
    rebuilds still refresh `--emit-deps` without loading LLVM or checking ASTs.
  - **`check`**: writes the depfile targeting `emit_deps_path` with all opened unit, embed, plan,
    and test-module inputs.
