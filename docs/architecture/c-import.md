# G0.3 Automatic C Header Interop (`c-import`)

> Status — implemented. Reviewed at `6d5078379`.

> **Shipped (G0.3):** Native parser grammar for `import c "<header>" [as <alias>];` and `const <alias> = @import_c("<header>");` (`Import.c_header`, `ast_codec_version = 4`), declarative `[c-interop]` manifest configuration in `agni.toml`, deterministic `.agni/cimport/` caching, runtime `libclang` + `clang` AST fallback, and unified C-import scanning across `check`, `build`, `test`, and `agni lsp` are implemented.

> Architecture and migration plan for source-level C header imports (`import c "header.h" as alias;` / `@import_c("header.h")`), declarative `[c-interop]` configuration in `agni.toml`, Tier 1 `libclang` / AST translation, deterministic `.agni/cimport/` caching, and migration of `stdlib` and `agni-packages` C-FFI bindings.

---

## 1. Problem Statement & Baseline Audit

Agni already provides low-level C interop primitives (`extern C fn`, `c struct`, `c union`, `c enum`, `c opaque`), a runtime-loaded `libclang` translator (`agni bind-c`, implemented in `src/bind_c/`), and manifest-based `[c-import.<name>]` / `[c-source.<name>]` tables (`src/package/c_inputs.h`, `src/package/c_import_table.cc`, `src/package/c_source_table.cc`, `docs/manual/17-c-interop.md`).

However, real C libraries still require multi-step ceremony:

1. **No direct source import:** Calling a C library requires declaring `[c-import.<name>]` in `agni.toml` or running `agni bind-c` / custom Python scripts (`scripts/gen_vendor_bindings.py`, `third_party/vendor/*/bind.toml`, `packages/rhift/tools/gen-bindings.py`) to materialize generated `.agni` files before code can compile.
2. **Split configuration:** Header roots (`include`, `system_include`), preprocessor macros (`define`), link libraries (`libs`, `library-dirs`), vendored stages (`vendor-stage/<lib>/include`), and system package discovery (`pkg-config`) live in separate mechanisms.
3. **Check / IDE friction:** `[c-import.<name>]` only runs inside `build` / `run` / `test`, causing `agni check` and `agni lsp` to fail with `PKG0002` until an explicit build runs.
4. **Tier 1 string `#define` gap:** Object-like integer and float `#define`s are bound, while string literal macros (`#define ZLIB_VERSION "1.3.1"`) are skipped with `E0606`.

G0.3 turns C header interop into a zero-ceremony compiler feature backed by the existing verified C ABI lowering and runtime `libclang` infrastructure, while preserving `unsafe { ... }` boundaries and keeping safe idiomatic Agni wrappers in `std` and first-party packages.

---

## 2. Source Syntax & Ergonomics

### 2.1 Syntax Recommendation: `import c` (Primary) & `@import_c` (Builtin Alias)

G0.3 recommends **`import c "<header>" [as <alias>];`** as the primary source syntax, with **`@import_c("<header>")`** supported as an equivalent module/constant binding form where macro/attribute style is desired:

| Form | Example | Semantics |
|---|---|---|
| Primary statement | `import c "zlib.h" as zlib;` | Binds `zlib.h` into a cached module scoped under local identifier `zlib` |
| Unaliased default | `import c "sqlite3.h";` | Derives module alias from header stem (`sqlite3`) when unambiguous |
| System / angled root | `import c "<vulkan/vulkan_core.h>" as vk;` | Searches configured system include / `pkg-config` / SDK roots cleanly |
| Expression alias | `const zlib = @import_c("zlib.h");` | Compiles identically to `import c`; binds a compile-time C namespace handle |

**Why `import c "<header>" as <alias>;` is preferred:**
- Matches Agni's existing module import grammar (`src/parser.cpp` `import std::io as io;`), avoiding ad-hoc nested macro syntax.
- Makes all C symbols visible through an explicit namespace (`zlib::zng_deflate`, `sqlite::sqlite3_open_v2`) so multiple C headers never pollute the calling module scope.
- Fits cleanly into `agni lsp` hover, completion, and go-to-definition (`kBannerFrom` source origin metadata in `src/ffi/bind_c/bind_c.h`).

Every imported `extern C fn` call, imported C function-pointer invocation, `c union` field read, and raw pointer dereference stays `unsafe` (`E0830`), enforcing the core safety invariant: raw C header bindings are ergonomic to consume, while safe Agni facades encapsulate lifetimes, null checks, and error translation.

Header paths are untrusted input:
- Local header specifiers (`import c "include/foo.h"`) MUST satisfy `SafeRelativePath` (`src/ffi/bind_c/manifest.h`: normalized `/`-separated path; no `..`, leading `/`, backslash, drive colon, or UNC path).
- System-rooted specifiers (`import c "<vulkan/vulkan_core.h>"`) resolve strictly inside declared `system_includes`, `pkg_config` roots, or `clang_builtins`.
- Every transitively `#include`d file opened during parsing is canonicalized (`fs::canonical`) and confined to the allowed roots for that import; any file outside confinement aborts translation without writing output.

### 2.2 Before / After Examples

#### Example A: Calling `zlib` (`deflateBound` / `zlibVersion`)

**Before (manual `extern C fn` + build wiring, or Python script + `bind.toml`):**
```agni
module app::compress;

c opaque z_stream;
extern C fn zlibVersion(): (const c_char*)?;
extern C fn compressBound(sourceLen: c_ulong): c_ulong;

pub fn bound(len: c_ulong): c_ulong {
    // SAFETY: compressBound is a pure C size computation.
    unsafe { return compressBound(len); }
}
```

**After (`G0.3`):**
```agni
module app::compress;
import c "zlib.h" as zlib;

pub fn bound(len: usize): usize {
    // SAFETY: compressBound is pure; ZLIB_VERSION is static C string data.
    unsafe { return zlib::compressBound(len as c_ulong) as usize; }
}
```

#### Example B: Calling `sqlite3` (`sqlite3_open_v2` / `sqlite3_close`)

**Before (hand-written FFI declarations + struct/constant copies):**
```agni
module app::db;

c opaque sqlite3;
const SQLITE_OK: c_int = 0;
const SQLITE_OPEN_READWRITE: c_int = 2;
const SQLITE_OPEN_CREATE: c_int = 4;
extern C fn sqlite3_open_v2(
    filename: const c_char*, ppDb: (sqlite3*?) *?, flags: c_int, zVfs: (const c_char*)?,
): c_int;
extern C fn sqlite3_close(db: sqlite3*?): c_int;
```

**After (`G0.3`):**
```agni
module app::db;
import c "sqlite3.h" as sql;

pub fn probe_memory(): i32 {
    var db: sql::sqlite3*? = null;
    // SAFETY: c":memory:" is static NUL-terminated; sqlite3_close handles opened handle.
    unsafe {
        let rc = sql::sqlite3_open_v2(
            c":memory:".ptr(), &raw mut db, sql::SQLITE_OPEN_READWRITE | sql::SQLITE_OPEN_CREATE, null,
        );
        if (db != null) { discard sql::sqlite3_close(db); }
        return rc as i32;
    }
}
```

---

## 3. Package Manifest Configuration (`agni.toml` `[c-interop]`)

### 3.1 Declarative `[c-interop]` Table

Projects configure include paths, preprocessor defines, libraries, and external package discovery in a unified `[c-interop]` section in `agni.toml`:

```toml
[c-interop]
include_dirs = ["include", "${VULKAN_SDK}/Include"]
system_includes = ["${VULKAN_SDK}/Include"]
defines = ["SQLITE_THREADSAFE=1", "WIN32_LEAN_AND_MEAN"]
libs = ["sqlite3", "z"]
library_dirs = ["vendor/lib"]
pkg_config = ["sqlite3 >= 3.40", "zlib"]
clang_builtins = true
strip_prefix = "crux_sqlite_3_"

[c-interop.target.windows-x64]
libs = ["sqlite3"]
defines = ["_CRT_SECURE_NO_WARNINGS"]

[c-interop.target.linux-x64]
pkg_config = ["sqlite3", "zlib", "wayland-client"]
```

For multi-header disambiguation or multiple distinct symbol-prefix / overlay configs in one package, named sub-tables `[c-interop.<name>]` inherit defaults from `[c-interop]`. Existing `[c-import.<name>]` tables (`src/package/c_inputs.h`) remain supported as aliases feeding the same cache pipeline (`PKG0001` rejects conflicting duplicate rules).

### 3.2 Field Reference & Security Validation

All manifest values remain untrusted input governed by strict bounds (extending `kMaxCImports` / `kMaxCImportIncludes` / `kMaxCImportDefineBytes` in `src/package/c_inputs.h`):

| Field | Semantics | Validation & Confinement |
|---|---|---|
| `include_dirs` | Project / SDK header search paths whose declarations ARE bound | Package-relative; `${ENV}/sub` allowed in root package ONLY (dependencies stay package-confined); no `..` escapes |
| `system_includes` | Read-only `-isystem` roots (SDK / CRT headers referenced by types only) | Same confinement rules (`${ENV}/sub` root-package only); items in `-isystem` emit only if referenced |
| `defines` | Macro definitions (`NAME` or `NAME=VALUE`) | Printable ASCII only; `NAME` verified as valid C identifier |
| `libs` | Libraries passed to linker (`-l<name>` / `<name>.lib`) | Non-empty library stem; no flag injection (`-` and `:` prefixes rejected) |
| `library_dirs` | Linker library search paths (`-L<dir>` / `/LIBPATH:<dir>`) | Package-relative; `${ENV}/sub` allowed in root package ONLY; no `..` escapes |
| `pkg_config` | `pkg-config` package specs (`name` or `name >= ver`) | Root package only; direct argv spawn (no shell) with `--` (`pkg-config --cflags --libs -- <specs>`); specs starting with `-` rejected; **only** `-I`, `-isystem`, `-D`, `-l`, `-L` extracted while rejecting `-l:...`, `-l-*`, `-fplugin=`, `-Xclang`, `@resp`, `-Wl,...` with `PKG0001` |
| `clang_builtins` | Mount clang resource `include/` (`<stddef.h>`, `<stdint.h>`) | Default `true`; located beside configured `AGNI_CLANG` / `libclang` without loading `libclang` on cache hit |
| `strip_prefix` | Strip vendored symbol prefix while emitting `@link::name("<raw>")` | Maps C symbols cleanly without losing symbol isolation |

### 3.3 Automatic Discovery of Vendored Dependencies (`vendor-stage/include` & `[c-source.*]`)

When a package (or `stdlib`) declares `[c-source.<name>]` entries or stages built C artifacts in `<build_root>/vendor-stage/<lib>/include` (already established by `CMakeLists.txt` `AGNI_VENDOR_STAGE` for `argon2`, `aws-lc`, `blake3`, `c-ares`, `llhttp`, `lz4`, `nghttp2`, `ngtcp2`, `sqlite`, `zlib-ng`, `zstd`):
- Any package-local `[c-source.<name>]` `headers` / `includes` directories and `<dep>/include` directories from `vendor-stage` are automatically appended to the effective `include_dirs` list in deterministic dependency order.
- Libraries produced by `[c-source.<name>]` are automatically linked without duplicating `libs` entries.
- Header resolution runs in a deterministic fixed search order: calling file's directory -> `[c-interop].include_dirs` -> auto-discovered `[c-source]` / `vendor-stage` dirs -> `[c-interop].system_includes` -> root `pkg_config` dirs -> `clang_builtins`, with transitive inclusion confined to these canonical roots (`SafeRelativePath` enforced on every entry header).

---

## 4. Header Translation Engine (Tier 1 + Tier 2 Boundary)

### 4.1 Toolchain Architecture: Runtime `libclang` + `clang` AST Dump Fallback

CMake configures the Clang driver with `AGNI_CLANG` and the shared library with `AGNI_LIBCLANG_LIBRARY`. See [native tool settings](build-identity.md#build-and-runtime-settings).
- **Primary backend (`libclang`)**. Agni loads libclang when needed. Set `AGNI_LIBCLANG` to the absolute path of the desired library. Otherwise a development build uses the configured path and an installed build checks the host LLVM directories. An invalid explicit path produces an error.
- **Secondary fallback (`clang -Xclang -ast-dump=json` + `-E -dM`):** If `libclang` is unavailable on a host that has `clang` (`AGNI_CLANG` selects an absolute path), `agni` runs a paired two-pass invocation: `clang -fsyntax-only -Xclang -ast-dump=json` (for types/functions/structs/enums, omitting `-nostdinc` when host CRT/SDK headers are needed unless explicit `system_includes` supply them) plus `clang -E -dM` (because `-ast-dump=json` omits `#define` macros) normalized into the same internal AST/macro model, failing cleanly if neither `libclang` nor `clang` exists.
- Both paths share an explicit 600s parse timeout (`--timeout SECONDS`) and read headers strictly inside confined roots (`manifest.cpp`).

### 4.2 Tier 1 Type, Layout, and Constant Mapping

Tier 1 covers the portable C ABI subset verified against clang codegen (`docs/manual/17-c-interop.md`, `src/ffi/bind_c/bind_c.cc`):

| C Construct | Target-Aware Agni Emission | Notes |
|---|---|---|
| `char` / `signed char` / `unsigned char` | `c_char` / `c_schar` / `c_uchar` | Exact C signedness per target ABI |
| `short` / `unsigned short` | `c_short` / `c_ushort` | 16-bit |
| `int` / `unsigned int` | `c_int` / `c_uint` | 32-bit |
| `long` / `unsigned long` | `c_long` / `c_ulong` | 32-bit LLP64 (Windows) vs 64-bit LP64 (Linux / macOS) |
| `long long` / `size_t` / `ptrdiff_t` / `_Bool` | `c_longlong` / `c_size` / `c_ptrdiff` / `c_bool` | Fixed per target pointer/ABI width |
| `<stdint.h>` exact types (`uint32_t`, `int64_t`, ...) | `u32`, `i64`, `i8`..`u64`, `i128`/`u128` | Preserves explicit bit-width ergonomics |
| `float` / `double` | `f32` / `f64` | IEEE-754 |
| `T*` / `const T*` in function parameters/returns | `T*?` / `(const T*)?` (or `T*` if `_Nonnull`) | Nullability-safe by default at C edge |
| `T*` / `const T*` in struct/union fields | `T*` / `const T*` | Preserves flat pointer layout |
| Fixed parameter array `const float m[4]` | `(const f32*)?` | Decays identically to C pointer ABI |
| `typedef R (*fn_t)(A, B);` | `pub type fn_t = extern C fn(A, B): R;` | Crosses ABI as `fn_t?` when nullable; calling `fn_t` requires `unsafe` |
| `c union U` / `T*` dereferences | `pub c union U` / `T*` | Reading union fields and dereferencing raw pointers require `unsafe` |
| Calling conventions (`ms_abi`, `sysv_abi`, `__vectorcall`) | `extern <abi> fn(...)` | Exact ABI attribute propagation |
| `struct S { ... };` / `union U { ... };` | `pub c struct S` / `pub c union U` | Propagates `@layout::align(N)`, `@layout::packed(N)`, `@layout::bits(K)` |
| Anonymous C11 fields / unnamed inner structs | `S_0`, `S_inner` synthetic records | Preserves exact byte offset & alignment |
| Incomplete `struct Handle;` (only via pointer) | `pub c opaque Handle;` | Type-safe opaque handle pointer |
| Named `enum E { A = 0, B = 7 };` | `pub c enum E: <underlying> { ... }` | Exact signed/unsigned C enum width |
| Unnamed `enum { N = 4 };` | `pub const N: <underlying> = 4;` | Constant integer values |
| Integer / float `#define NAME 42` / `2.5` & `static const` | `pub const NAME: <type> = ...;` | Bound when clang constant-evaluates expression |
| **New in G0.3:** String `#define VER "1.3.1"` | `pub const VER: CStr = c"1.3.1";` | Literal C strings directly usable via `.ptr()` |
| C name colliding with Agni keyword (`type`, `in`, ...) | `@link::name("type") pub extern C fn type_(...)` | Symbol preserved; valid Agni identifier |

Layout verification invariant: every bound `c struct` / `c union` verifies `size`, `align`, and field `offset_bits` reported by `libclang` against Agni's `record_layout` engine; any record whose ABI layout cannot be represented identically (for example hidden packed union fields or unnamed nonzero bitfield gaps) is rejected from emission rather than mislaid out.

### 4.3 Tier 2 Boundary, Diagnostics & Escape Hatches

Constructs outside Tier 1 **never silently miscompile**:
1. **Explicit diagnostics:** Unsupported declarations emit structured skip records into the cache manifest (`[[skipped]]`) and a summary diagnostic (or `E0606` / `W0606` with `--c-interop-warn`):
   - Function-like macros (`#define MIN(a, b) ...`) and token-pasting macros.
   - `static inline` C header functions (no linker symbol exists in the compiled `.lib` / `.a` / `.so`).
   - `va_list` APIs (note direct variadic `...` functions are supported; `va_list` is skipped).
   - Non-C constructs (`class`, templates, namespaces in C++ headers without `extern "C"`).
   - `long double`, bit-fields in unions, and packed unions.
2. **Escape hatches (always supported):**
   - **Tiny C shim via `[c-source.<name>]`:** Wrap complex C macros or `static inline` helpers into plain C functions in 10 lines of C compiled alongside the package.
   - **Overlay annotations (`src/ffi/bind_c/overlay.h`):** Supply explicit SAL/nonnull/COM/type overrides when headers lack annotations.
   - **Manual `extern C fn`:** Always remains valid for single symbols, inline assembly shims, or esoteric ABIs.

---

## 5. Deterministic Caching & Build Pipeline Integration

### 5.1 Cache Key & On-Disk Layout

Generated modules are stored under `.agni/cimport/` (project root state directory):

```text
.agni/
  cimport/
    <target>-<hash>.agni              # Deterministic LF-normalized generated Agni module
    <target>-<hash>.manifest.toml   # Inputs (paths + BLAKE3), options digest, [[skipped]] report
```

The 64-hex BLAKE3 request `<hash>` determines the cache filename **without** needing transitive `#include` discovery upfront, hashing:
1. `kGeneratorVersion` (`src/ffi/bind_c/manifest.h`).
2. Canonical target triple (e.g., `x86_64-pc-windows-msvc`, `x86_64-unknown-linux-gnu`).
3. Validated `<header>` specifier + canonical calling directory (for relative header resolution).
4. Canonical `[c-interop]` options digest (`defines`, confined `include_dirs`/`system_includes` roots, `clang_builtins`, `strip_prefix`, `dylib_table`, resolved `pkg_config` flags) + optional overlay file `text_digest()`.
5. Configured `libclang` / `clang` binary identity digest.

The companion `<target>-<hash>.manifest.toml` records the full list of transitively opened headers (`root`, `path`, normalized `text_digest()` BLAKE3) plus the `output` BLAKE3 digest of `<target>-<hash>.agni`.

### 5.2 Zero-Overhead Warm Path & Tool Integration

- **`agni build` / `agni run` / `agni test`:**
  1. Scan `import c` / `@import_c` sites during source planning (`src/source_plan.cpp`) alongside `[c-interop]` manifest rules.
  2. Compute request `<target>-<hash>`; if `.agni/cimport/<target>-<hash>.agni` and `.manifest.toml` exist, verify EVERY recorded transitive header's current `text_digest()` matches AND verify `.agni` matches the manifest's `output` digest — on match, **skip `libclang` completely** (sub-millisecond stat + BLAKE3 check, zero DLL load).
  3. On miss, translate once into `.agni/cimport/<target>-<hash>.agni`, register its module root in the module graph, and propagate `[c-interop]` `libs` / `library_dirs` / `pkg_config` link args to linking (`scripts/link_command.cmake` / `project.cpp`).
- **`agni check`:** Unlike legacy `[c-import]` (`PKG0002` failure until `build`), `agni check` generates `.agni/cimport/<target>-<hash>.agni` on cache miss unless `--locked` forbids mutation or `vendor/cimport/` is active.
- **LSP (`agni lsp`, `src/lsp/`):** Resolves cached `.agni/cimport/<target>-<hash>.agni` directly for semantic diagnostics, hover types, autocomplete, and go-to-definition back to the underlying C header line.
- **`--offline` & `--locked`:**
  - `--offline`: fully supported — header translation uses only local/vendored headers and local `libclang`/`clang` with zero network I/O.
  - `--locked`: verifies `agni.lock` `[[c_import]]` (`headers`, `output`, `options`, `generator`) digests match; teams without `libclang` in CI can commit `vendor/cimport/` (`agni bind-c --vendor`) so builds and checks read committed `.agni` snapshots directly while `--locked` guarantees zero header drift (`PKG0007`).

---

## 6. Migration Plan (`stdlib`, `agni-packages`, and Manual)

### 6.1 Stdlib Vendored C Bindings (`stdlib/std/sys/vendor/`)

Currently `stdlib/std/sys/vendor/` holds generated low-level files (`argon2.agni`, `awslc.agni`, `blake3.agni`, `llhttp.agni`, `lz4.agni`, `nghttp2.agni`, `zlib.agni`, `zstd.agni`) produced via `scripts/gen_vendor_bindings.py` + `third_party/vendor/*/bind.toml` (plus `c-ares`, `curl`, `ngtcp2`, `sqlite`).

**Migration rule:** Keep every safe Agni facade (`std::compress`, `std::crypto`, `std::http::parser`, `std::http::core::h2`, `std::sql`, `std::net`) intact cleanly on top, and replace manual/script-generated vendor leaves with `[c-interop]` + `import c`:
1. Stage 1 (`sqlite`, `zlib-ng`, `zstd`, `lz4`, `blake3`, `argon2`): switch safe wrappers to `import c` referencing `vendor-stage/<lib>/include`; retire corresponding `third_party/vendor/<lib>/bind.toml` allow-lists once symbol parity & zero unused warnings match.
2. Stage 2 (`llhttp`, `nghttp2`, `ngtcp2`, `aws-lc`, `c-ares`, `curl`): migrate complex callback/crypto bindings, retaining thin `[c-source]` C shims only where C headers rely on inline functions or complex macros.
3. Retire `scripts/gen_vendor_bindings.py` cleanly once all 11 vendored libraries build through `[c-interop]`.

### 6.2 `agni-packages` C-FFI Bindings

Each first-party package in `agni-packages` moves off custom scripts / manual `extern C fn` blocks onto `[c-interop]` + `import c` behind safe package APIs:
- **`rhift`:** Replace `packages/rhift/tools/gen-bindings.py` COM/Vulkan binding generation steps with `[c-interop]` (retaining `--com` / overlay integration for `d3d12.h`, `dxgi1_6.h`, `dcomp.h`, `vulkan_core.h`) or phased `[c-interop]` COM flags.
- **`veyl`:** Migrate DirectWrite (`dwrite_3.h`), FreeType, HarfBuzz, Fontconfig, XCB/Wayland, and UIA/AT-SPI2 C bindings to `[c-interop]` + per-target `[c-interop.target.*]`.
- **`syn` (secret storage) & OS-driver packages (`warp` SQLite/ODBC drivers):** Replace manual Win32 DPAPI / CredReadW / macOS Keychain / libsecret / ODBC / SQLite `extern C fn` declarations with `import c` behind safe handle wrappers.

### 6.3 Manual & Documentation Updates

Update `docs/manual/17-c-interop.md` (and `docs/manual/README.md` / `25-native-interop.md` where cross-referenced):
- Promote `import c "header.h" as alias;` (`@import_c`) + `[c-interop]` as the **primary, recommended** way to call C from Agni.
- Move manual `extern C fn` declarations into an **"Escape hatch: manual declarations"** subsection clearly scoped to inline-assembly/linker-trick shims or environments where headers cannot be supplied.
- Run the standing migration sweep (G0.10) across `stdlib/`, `tests/`, `examples/`, and `agni-packages` for remaining hand-written C header duplicates before marking G0.3 complete.

---

## 7. Implementation Phases & Verification Gates

| Phase | Scope | Verification Gate |
|---|---|---|
| **G0.3.1 — Parser & `[c-interop]` Manifest** | Add `import c` / `@import_c` parsing (`src/parser.cpp`), `[c-interop]` schema + `vendor-stage` auto-discovery (`src/project.{hpp,cpp}`), cache key wiring in `.agni/cimport/` across `check`/`build`/`test` | Unit + integration tests: parse, alias resolution, `PKG0001` untrusted-path & `pkg-config` flag injection rejection, warm cache skips `libclang` load |
| **G0.3.2 — Tier 1 Engine Polish & AST Fallback** | Add `#define` C string constant emission (`CStr`), `clang -Xclang -ast-dump=json` fallback, clear Tier 2 skip diagnostics, and `agni lsp` integration | Differential tests on real headers (`zlib`, `sqlite3`, LLP64 vs LP64 `c_long`, bitfields, `#define` strings, macro/inline skips), offline `--locked` CI test |
| **G0.3.3 — Migration & Docs Sweep** | Migrate `stdlib/std/sys/vendor/*` + `agni-packages` (`rhift`, `veyl`, `syn`, SQL drivers) + update `docs/manual/17-c-interop.md` | Full Windows + Linux CI test suites pass; zero broken manual examples (`agni check` / `agni test`); clean G0.10 sweep |
