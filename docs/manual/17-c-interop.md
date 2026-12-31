# C interop

Agni calls C and C calls Agni cleanly through C ABI types (`c_int`, `c struct`, `c union`, `c enum`, `c opaque`). The **preferred, recommended way** to call a C library is **declarative header interop**: configure `[c-interop]` in `agni.toml` and import headers directly in source via `import c "<header>" as <alias>;` or `@import_c("<header>")`. The compiler resolves and caches the generated Agni bindings under `.agni/cimport/` through `libclang`, links configured libraries automatically, and keeps `unsafe { ... }` boundaries intact at C calls, `c union` reads, and raw pointer dereferences.

When fine-grained manual ABI layout, custom calling conventions, variadic signatures, or hand-tuned Tier 2 bindings are needed, Agni also provides manual `extern C fn` / `export C fn`, `[c-import.<name>]` / `agni bind-c`, and runtime loading (`std::dylib`) as explicit escape hatches. Exported C storage follows (`docs/Agni_Language_Spec.md` section 14). A prebuilt library inside your package (a static library or a DLL's import library) links by name from `library_dirs` / `library-dirs`; C / C++ sources under `[c-source.*]` are compiled and linked into the program.

## Mental Model

Think of the C ABI boundary as an **explicit trust wall** between Agni's checked world and C's unchecked binary interface:

```text
  Safe Agni code  ──(wrapper module: Slice, StringView, fails E, drop fn)──►  unsafe { ... }
                                                                                    │
  • C functions:   extern C fn / export C fn / extern <abi> fn                      ▼
  • C data types:  c_* scalars, c_bool, c struct, c union, c enum, c opaque, T*?
  • C strings:     c"..." (CStr) / w"..." (WStr) / CString / WString  ──► .ptr() (never StringView)
```

1. **Exact target ABI lowering:** Native Agni structs and `enum`s let the compiler reorder fields or pack tags freely. Types marked `c struct`, `c union`, `c enum`, `c_bool`, and `c_*` freeze layout and register/stack classification to match the target C compiler (MSVC x64, System V x64, or AAPCS64).
2. **Three ways in, one safety wall:** Whether bindings come from `import c "..."` (`[c-interop]`), generated modules (`agni bind-c` / `[c-import.*]`), manual `extern C fn` declarations, or `std::dylib`, every foreign call, raw pointer dereference, C global access, and `c union` field access stays inside `unsafe { ... }` with a `/// SAFETY(...): ...` justification.
3. **No silent conversions:** `StringView` and `Slice<T>` never decay into raw pointers, `bool` never silently substitutes for `c_bool`, and a nullable pointer (`T*?`) never pretends to be non-null (`T*`). Every conversion is written at the boundary so mistakes show up at compile time.

## Why This Design

1. **Explicit `c"..."` / `w"..."` literals instead of automatic `StringView` coercion:** Agni `StringView` is a `(ptr, len)` fat slice: it is *not* NUL-terminated and *may* hold interior `\0` bytes. Allowing `StringView` to coerce to `const c_char*` would either read past a slice's end or silently truncate at an interior `\0`. Requiring `c"..."` (validated at compile time) or `CString.from(...)` (validated at runtime with `NulError`) prevents both bugs.
2. **Separate `c enum` and `c_bool` boundaries:** In C, an `enum` is just an integer that can arrive holding an undocumented value, and `_Bool` has a 1-byte `0`/`1` ABI. Keeping `c enum` open (requiring `_` in `match`) and requiring `c_bool` in C signatures prevents UB when foreign code passes unexpected bits.
3. **Nullable pointers (`T*?`) as the default C pointer shape:** C headers routinely accept or return `NULL` without marking it. Mapping C pointers to `T*?` (represented as a single machine pointer with a null niche) forces callers to check with `if let p = ptr` before reading or writing.
4. **Static panic-freedom proofs and ABI hashes for C hosts:** An Agni runtime trap (`P000x`) terminates the whole process, including a C/C++ caller. Providing `--deny-panic-from` and `--emit-header` (with `_Static_assert`s and an ABI hash symbol) turns subtle host crashes and header drift into build-time errors.

## Recommended: Declarative header interop (`import c` and `[c-interop]`)

Declare C include paths, preprocessor defines, libraries, and external packages in `agni.toml`:

```toml
[c-interop]
include_dirs = ["include"]
defines = ["SQLITE_THREADSAFE=1"]
libs = ["sqlite3", "z"]
library_dirs = ["vendor/lib"]
pkg_config = ["sqlite3 >= 3.40", "zlib"]
clang_builtins = true
```

In `.agni` sources, import a C header directly using any of the three equivalent declarative forms (omitting `as <alias>` derives an identifier from the header stem): `import c "<header>" as <alias>;`, `@import_c("<header>") as <alias>;`, or `const <alias> = @import_c("<header>");` (angled system specs like `import c "<zlib.h>" as zlib;` are also accepted; paths cannot use `\`, `:`, `.`, or `..` segments). Every imported C call, `c union` field access, and raw pointer dereference stays inside `unsafe { ... }`:

```agni ignore
module app::compress;

import c "zlib.h" as zlib;

pub fn bound(len: usize): usize {
    // SAFETY: compressBound is a pure C size calculation.
    unsafe { return zlib::compressBound(len as c_ulong) as usize; }
}
```

```agni ignore
module app::db;

import c "sqlite3.h" as sql;

pub fn probe_memory(): i32 {
    var db: sql::sqlite3*? = null;
    // SAFETY: c":memory:" is static NUL-terminated; sqlite3_close handles the opened handle.
    unsafe {
        let rc = sql::sqlite3_open_v2(
            c":memory:".ptr(), &raw mut db, sql::SQLITE_OPEN_READWRITE | sql::SQLITE_OPEN_CREATE, null,
        );
        if (db != null) { discard sql::sqlite3_close(db); }
        return rc as i32;
    }
}
```

Key properties of `[c-interop]` and `.agni/cimport/`:

- **Deterministic cache.** Generated bindings and manifests are cached by target and request under `.agni/cimport/`. Rebuilding with unchanged headers reuses the cached bindings.
- **Per-target overrides:** `[c-interop.target.<triple>]` (or platform aliases like `windows-x64`, `linux-x64`, `linux-arm64`) overrides or extends `include_dirs`, `defines`, `libs`, `library_dirs`, and `pkg_config`.
- **Cross-target SDK isolation:** When compiling C/C++ sources or running `bind-c` for a foreign target such as `linux-arm64`, pass `--target-sdk PATH` (or set `AGNI_TARGET_SDK`). Cross builds compile with `-nostdinc` plus explicit target/sysroot include roots and Clang builtin headers, enable PIC on Linux, sanitize host search variables (`CPATH`, `CPLUS_INCLUDE_PATH`, `LIBRARY_PATH`, `INCLUDE`, `LIB`, `PKG_CONFIG_*`), and refuse unisolated host `pkg-config` lookups. Target vendor archives are keyed by target profile so `x86_64` archives are never reused for `aarch64`.
- **Confinement & security:** Header specifiers and `#include` graphs are strictly confined to declared include roots; `${ENV}` expansions and `pkg_config` invocations are restricted to the root manifest (`PKG0001` in dependencies).
- **Safe facades:** Keep `unsafe { ... }` tightly scoped around raw `c_*` calls and expose safe Agni wrappers (`StringView`, `Slice`, `fails Error`, RAII `drop`) to callers.

## Escape hatch: manual `extern C fn`

When a binding needs custom hand-written signatures, variadic C functions, non-C calling conventions, or zero `libclang` dependency, declare `extern C fn` directly. `extern C fn` declares a function another object or library defines. It has no body, its name is
the linker symbol (no module prefix), and every call sits inside an `unsafe { }` block: the
compiler cannot see what the C side does, so the caller vouches for it (`E0830` otherwise).

```agni run expect-exit=7
module interop::abs;

extern C fn abs(x: c_int): c_int;

fn main(): i32 {
    var r: c_int = 0;
    // SAFETY: C's abs is defined for every int but INT_MIN.
    unsafe {
        r = abs(-7);
    }
    return r;
}
```

A C string argument is a [`c"..."` literal](03-types.md#c-string-literals-c-and-w) passed with
`.ptr()`: `strlen(c"crux".ptr())`, `CreateWindowExW(0, w"Class".ptr(), ...)`. The literal carries
its NUL; there is no implicit conversion from `StringView` or `CStr` to a pointer.

```agni run expect-exit=4
module interop::strlen;

extern C fn strlen(s: const c_char*): usize;

fn main(): usize {
    var n: usize = 0;
    // SAFETY: a c"..." literal is NUL-terminated static data.
    unsafe {
        n = strlen(c"crux".ptr());
    }
    return n;
}
```

Text built at run time goes through an owned `std::ffi::CString` (or `WString`, UTF-16, for
Windows `*W` calls): `CString.from(text)` copies the text and appends the NUL, or fails with a
`NulError` (its `position` is the first NUL) when the text holds one; `try_from_in(text, allocator)`
also reports allocator failure. `.ptr()` is valid while the `CString` lives unchanged; the memory
is freed on drop.

```agni run expect-exit=5
module interop::owned;

import std::ffi::CString;
import std::ffi::NulError;
import std::string::StringView;

extern C fn strlen(s: const c_char*): usize;

fn length(text: StringView): usize fails NulError {
    let owned = try CString::from(text);
    var n: usize = 0;
    // SAFETY: a CString is NUL-terminated and outlives the call.
    unsafe {
        n = strlen(owned.ptr());
    }
    return ok(n);
}

fn main(): i32 {
    return match length("hello") { ok(n) => n as i32, err(e) => 1, };
}
```

`text.to_cstring()` (`to_wstring()`) is the same copy as a `StringView` method. An API that takes
a `CStr` (the type of `c"..."`) also takes an owned string through `.as_cstr()` (`.as_wstr()`): a
view that borrows the owner, so it cannot outlive it and the owner cannot move while it is used.

```agni run expect-exit=3
module interop::views;

import std::ffi::CStr;
import std::ffi::NulError;

fn width(name: CStr): usize {
    return name.len();
}

fn run(): usize fails NulError {
    let owned = try "abc".to_cstring();
    return ok(width(owned.as_cstr()));
}

fn main(): i32 {
    return match run() { ok(n) => n as i32, err(e) => 1, };
}
```

Both programs link against the C runtime, so `abs` and `strlen` resolve there. A system library
joins the link line through `[target.<name>] libraries` in `agni.toml` (bare names, see
[Symbol names and system libraries](#symbol-names-and-system-libraries)). A prebuilt library
inside your package (a Rust `staticlib`, a C archive, a DLL's import library) is named in
`libraries` and found in `library-dirs`; the manifest never takes a file path (see
[Your own prebuilt libraries](#your-own-prebuilt-libraries-library-dirs)); a library you load
while the program runs goes through [`std::dylib`](#loading-libraries-at-run-time-stddylib).
C / C++ sources declared under `[c-source.*]` are compiled and linked into the program.

```agni expect-error=E0830
module interop::needs_unsafe;

extern C fn abs(x: c_int): c_int;

fn main() {
    let r = abs(-7);
}
```

## Called from C: `export C fn`

`export C fn` defines a function C code calls by its plain name, with the target's C calling
convention. Use `export C unsafe fn` when the function trusts pointers its foreign caller passes.

```agni run expect-exit=0
module interop::api;

export C fn api_version(): u32 {
    return 1;
}

fn main(): i32 {
    return 0;
}
```

A C function's name must be a plain ASCII C identifier (`E0603`); `main` and `crux_*` belong to
the runtime, and one symbol may be declared once in the whole program (`E0611`).

### Proving an entry never panics: `--deny-panic-from`

A panic ends the whole process, the C host included. A library can prove its C entries never
reach one:

```text
agni check lib.agni --deny-panic-from=api_version,api_hash --panic-allowlist=panics.txt
```

The check (also on `build` and `run`) follows every call from each named `export C fn` through
the program, generic instances and other modules included. A path to a panic is `E0613`, with the
shortest call chain: `api_hash -> lib::mix -> crux_panic (P0001)`. Panics are every run-time check
(`P0001` overflow, `P0002` division, `P0003` shift count, bounds, ...), `panic`, `crux_allocate` (allocation failure,
`P0005`) and any call through a function pointer, which could reach anything. Use the wrapping
operators (`+%`, `*%`, ...) and checked lookups to remove them, or accept one in the allowlist:

```text
# panics.txt: `name: reason`, one per line
lib::grow: n is a small count, never near u64 max
crux_allocate: the host gives the process enough memory
```

Names are `module::function` (`module::Type.method`), or the symbol for a C function. An allowlisted
function is not followed. A line without a reason, or a name that is no function of the program,
is `E0005`, so a stale allowlist fails instead of hiding a panic. The check reads the code before
LLVM optimization: a check that the optimizer would remove still counts.

The wrapper below uses a `fails` error helper with explicit bounds checks and wrapping arithmetic
(`-%`, `+%`), converting null pointers and overflow into C status codes without reaching any panic
(`agni check lib.agni --deny-panic-from=c_safe_add`):

```agni run expect-exit=0
module interop::fallible_c_api;

enum ApiErr {
    overflow,
}

fn checked_add(a: i32, b: i32): i32 fails ApiErr {
    if (b > 0 && a > 2147483647 -% b) {
        return err(.overflow);
    }
    if (b < 0 && a < -2147483648 -% b) {
        return err(.overflow);
    }
    return ok(a +% b);
}

export C unsafe fn c_safe_add(a: c_int, b: c_int, out: c_int*?): c_int {
    if let p = out {
        match checked_add(a, b) {
            ok(sum) => {
                unsafe {
                    *p = sum;
                }
                return 0;
            },
            err(e) => {
                match e {
                    .overflow => { return -2; },
                }
            },
        }
    }
    return -1;
}

fn main(): i32 {
    var dst: c_int = 0;
    var ok_rc: c_int = -1;
    var err_null: c_int = 0;
    var err_ovf: c_int = 0;
    unsafe {
        ok_rc = c_safe_add(20, 22, &raw mut dst);
        err_null = c_safe_add(20, 22, null);
        err_ovf = c_safe_add(2147483640, 100, &raw mut dst);
    }
    if (ok_rc != 0 || dst != 42) {
        return 1;
    }
    if (err_null != -1 || err_ovf != -2) {
        return 2;
    }
    return 0;
}
```

### Building a C library: `[lib]`

A package with a `[lib]` table builds a shared or static library a C (or C++) host links, instead
of an executable. Its root defines no `fn main`; its `export C fn`s are the library's interface.

```toml
[lib]
kind = "shared"   # or "static"
name = "cmath"    # optional; default: the package name
```

`agni build` writes `.agni/build/<profile>/` (or `.agni/build/<target>/<profile>/` for foreign
cross-targets) `cmath.dll` + import library `cmath.lib` on Windows targets,
`libcmath.so` on Linux targets (`kind = "shared"`, no `.exe` suffix even when built on a Windows host),
or the archive `cmath.lib` / `libcmath.a` (`kind = "static"`). A shared library exports exactly the `export C fn`s; everything else stays
local. The dev profile adds debug info (a PDB beside the DLL; DWARF inside the `.so`, and inside the
archive's objects). An unchanged rebuild is a no-op; deleting the import library relinks it.
Single files build the same with `agni build lib.agni --lib shared|static`.

Things a host must know:

- A panic still ends the whole process, the host included (prove entries panic-free with
  `--deny-panic-from` above).
- `std::env::args` is empty: the host owns the command line.
- A static library carries the Agni runtime: link at most one Agni static library into one host.
- `agni run` refuses a `[lib]` package; test it with `agni test` or a C host.

### The generated C header

`[lib] header = "include/cmath.h"` (or `agni build lib.agni --lib shared --emit-header include/cmath.h`)
writes one C11 header for the library, next to each build; never edit it by hand. It holds:

- one prototype per `export C fn`, with its `///` doc comment as `//` lines and its parameter
  names (a name C reserves gets a trailing `_`: `default_`);
- every `c struct` / `c union` an exported signature reaches, field for field, followed by
  `_Static_assert`s on its size, alignment and field offsets: a C compiler that lays a record out
  differently from Agni fails the host build instead of corrupting memory at run time;
- a `c enum` as its integer typedef plus `Name_member` constants; a `distinct` as its typedef;
- `Simd` fields as clang vector types (`crux_f32x4`), with an aligned-array struct elsewhere;
- `c opaque` types and native structs reached only through a pointer as opaque handles
  (`typedef struct Counter Counter;`);
- `CMATH_API`, `__declspec(dllimport)` for a Windows DLL, empty otherwise;
- a reference to `CMATH_CRUX_ABI_<hash>`, a symbol the library defines. Its hash covers all
  preceding header text, including the generator name.

When moving to the single `agni` executable, **regenerate the header and library together** and
recompile C and C++ callers. The new generator name changes the hash even when the declarations
stay the same. If the linker reports `undefined symbol CMATH_CRUX_ABI_...`, check that the
include path and library path point to the same build.

The header compiles as C11 and C++17 (`extern "C"`). It is written for the build's target
(`c_long`, sizes). Header generation reports `E0614` for records with
bitfields, packed records, types with no C spelling and types that would
share the same C name.

The header round-trips: `agni bind-c` over it gives back the library's declarations (same
signatures, record layouts and enum values; a `c enum` / `distinct` comes back as its integer
type, since C keeps no more). So a second Agni package can bind an Agni library like any C one.
The `_Static_assert`s are the guard against drift: a host compiled with `-fpack-struct`, or a
hand-edited copy whose records no longer match, fails to compile. Rebuilding the library
rewrites the header, so ship the header from the same build as the library.

## C function pointers: `extern C fn(T): R`

A C callback is a code pointer with the C calling convention: `extern C fn(T): R`. Naming an
`export C fn` (or an `extern C fn`) in value position gives that type, so it can be handed to C
(a sort comparator, a message handler, a window procedure) or kept in a local. C can hand
pointers back the same way. The parts follow the C signature rules above (`E0609` for a native
type such as `bool`), and only `extern C` exists as a convention (`E0608`).

A call through a C function pointer needs an `unsafe { }` block (`E0830`): the pointer may come
from C, and the compiler cannot see what it points at. Records travel by value with the same
rules as direct C calls. A C pointer never converts to a native `fn(A): R` or back (`E0102`).
A `void*` parameter carries the caller's context through C back into the callback:

```agni run expect-exit=0
module interop::callbacks;

export C fn bump(context: void*, by: c_int): c_int {
    let counter = context.cast<i32>();
    unsafe { counter.write(counter.read() + by); }
    return 0;
}

fn notify(handler: extern C fn(void*, c_int): c_int, context: void*) {
    unsafe { handler(context, 2); }
}

fn main(): i32 {
    var count: i32 = 40;
    notify(bump, (&raw mut count).cast<void>());
    if (count != 42) {
        return 1;
    }
    return 0;
}
```

A `c struct` or `c union` field may be an `extern C fn(T): R` (an ops table, a window class's
procedure); call it as `ops.f(x)` (or `(ops.f)(x)`) in `unsafe`. A field and a method of one
type never share a name (`E0101`), so `ops.f(x)` calls the field when the type has no method `f`.
An optional pointer, `(extern C fn(T): R)?`, may be null: unwrap it first
(`if let f = ops.f { f(x) }`); calling it directly is `E0102`, as is calling a field that is no
function pointer. A part may be `c_bool`, never native `bool`.

## C callbacks with user data

C APIs that call back (a window procedure's `GWLP_USERDATA`, Vulkan's `pUserData`) carry one
`void*` of your state. `new` is the box: the `own T` it returns never moves its allocation, so
`&raw mut *owner` is a stable address for as long as the owner lives. The callback casts the
pointer back in `unsafe`. Keep the owner alive (and unmoved-from) until C stops calling.

Other pieces for the same code:

- A C out-array (`VkExtensionProperties[count]`): `list.try_resize_zeroed(count)` on an
  `ArrayList<T>` of a Plain `T`, then pass `list.as_mut_slice().as_mut_ptr()`.
- A C string coming back (`char name[256]`, a `const char*` in callback data):
  `CStr.from_ptr_bounded(&owner, ptr, max)` (unsafe, reads at most `max` bytes, null when no NUL),
  then `.eq(c"..")` or `.to_ascii_lossy(&mut buf)` for logs.
- A function table loaded at run time that a callback must reach: a `static` of
  `Atomic<(extern C fn(..): R)?>` per entry, or `static TABLE: Once<Table>` (`TABLE.set(t)` once,
  `TABLE.get()` in the callback; `std::sync::Once` is Rust's `OnceLock`).

```agni run expect-exit=0
module c_interop::user_data;

import std::atomic::Atomic;

struct Counter {
    hits: i32;
}

static HOOK: Atomic<(extern C fn(void*))?> = Atomic::new(null);

export C fn on_event(user: void*) {
    unsafe {
        let counter: Counter* = user.cast<Counter>();
        (*counter).hits += 1;
    }
}

// Stands in for the C library that stores `user` and calls back later.
fn fire(user: void*) {
    if let f = HOOK.load() {
        unsafe {
            f(user);
        }
    }
}

fn main(): i32 {
    HOOK.store(on_event);
    var counter = new Counter { hits: 0 };
    let user: Counter* = &raw mut *counter;
    fire(user.cast<void>());
    fire(user.cast<void>());
    return counter.hits - 2;
}
```

## Other calling conventions: `extern <abi> fn`

`C` is the target's own C convention. The other names pick a fixed x86-64 convention on any
host, for declarations, `export` definitions and pointer types alike:

| Name | Meaning |
|---|---|
| `C` | the target's C convention |
| `sysv64` | System V x86-64 (`__attribute__((sysv_abi))`), x86-64 only |
| `win64` | Microsoft x64 (`__attribute__((ms_abi))`), x86-64 only |
| `efiapi` | UEFI: `win64` on x86-64, `C` on aarch64 |
| `vectorcall` | Microsoft `__vectorcall`, windows-x64 only; HFA / HVA records (1-4 members of one float / vector type) go in free XMM registers, other records and `i128` follow `win64` |

```agni arch=x86_64
module app;
extern win64 fn ms_entry(a: c_int): c_int;          // a Windows-convention symbol on Linux
export sysv64 fn sysv_entry(a: c_int): c_int { return a + 1; }
extern sysv64 fn on_event(code: c_int): c_int { return code * 2; }   // body form
```

The body form `extern <abi> fn f(..) { .. }` is an Agni-local function (no C symbol, so no
`@link::name`: `E0603`) that is safe to call and whose address is an `extern <abi> fn(..)`
pointer: a callback for C without exporting a name. Write `extern <abi> unsafe fn` to make
calling it unsafe (its address is still an `extern <abi> fn(..)` pointer). The convention is part of the pointer type: `extern C fn(c_int): c_int` and
`extern win64 fn(c_int): c_int` never convert, even on Windows where both use the same
registers (`E0102`). An unknown name, a 32-bit-only convention (`stdcall`, `fastcall`,
`thiscall`, `cdecl`: write `C` on x86-64), or a name the target lacks is `E0608`; `...` needs
`extern C` (`E0871`).
`agni bind-c` binds `ms_abi` / `sysv_abi` / `__vectorcall` declarations and pointers under
these names.

A body-form function can be generic. Each instance has its own function
pointer. The signature must still use types the C convention can pass.
Here the callback takes a pointer to `Item<T>`. Passing a bare `T` by
value would give `E0609`.

```agni run expect-exit=42
module interop::generic_callback;

struct Item<T> { id: i32; value: T; }

extern C fn item_id<T>(item: Item<T>*): i32 {
    unsafe { return (*item).id; }
}

fn main(): i32 {
    var item = Item<u8> { id: 42, value: 1 };
    let callback: extern C fn(Item<u8>*): i32 = item_id<u8>;
    unsafe { return callback(&raw mut item); }
}
```

```agni expect-error=E0609
module interop::bare_parameter;

extern C fn accept<T>(item: T): i32 {
    return 0;
}
```

## C variadics: `...`

An `extern C fn` import may end its parameters with `...` (`printf`, `snprintf`, `open`). A call
passes the fixed arguments as usual, then any number of extra ones; LLVM applies each target's
variadic convention. Agni never promotes an extra argument implicitly: it must already have a C
default-promoted type, which is `c_int` / `c_uint` or a wider integer, `f64`, a raw or nullable
pointer, or an `extern C fn(..)` pointer (`E0870` names the fix otherwise). An integer literal
there is a `c_int`.

```agni
module interop::variadic;

extern C fn printf(format: const c_char*, ...): c_int;

fn report(count: u8, ratio: f32, total: u64) {
    unsafe {
        printf(c"%d %f %llu\n".ptr(), count as c_int, ratio as f64, total);
    }
}
```

```agni expect-error=E0870
module interop::variadic_float;

extern C fn printf(format: const c_char*, ...): c_int;

fn report(ratio: f32) {
    unsafe { printf(c"%f\n".ptr(), ratio); }
}
```

`f32` needs `as f64`; `bool`, `c_char` and 8 / 16-bit integers need `as c_int`; a `c enum` or
`distinct` needs `.repr()`; a `StringView`, slice or reference needs an explicit pointer
(`.ptr()`, `&raw x`); untyped `null` needs a type (`let none: void*? = null;`). `...` is refused
on an Agni definition or `export C fn` (`E0871`): Agni defines no C variadic functions. An
`extern C fn(const c_char*, ...): c_int` pointer type (a variadic looked up at run time) is
allowed and called with the same rules.

## Nullable pointers at the C boundary: `T*?`

A C pointer that may be `NULL` is `T*?` in Agni (a const one `(const T*)?`, a callback that
may be missing `(extern C fn(T): R)?`). In a C signature or a C function pointer type it
crosses as one plain C pointer: `null` goes to C as `NULL`, and a `NULL` from C arrives as
`null`, so an `if let` checks it before use. A plain `T*` promises C it is never `NULL`. A
`T*?` is one pointer word everywhere (`null` is the null pointer), so it is also a valid
`c struct` field: `c struct Node { next: Node*?; id: u32; }` has C's layout. Other optionals
(`i32?`, a `c struct?`, a native `(fn(T): R)?`) have no C form (`E0609`).

```agni run expect-exit=0
module interop::nullable;

export C fn first_or(values: (const c_int*)?, fallback: c_int): c_int {
    if let p = values {
        unsafe { return p.read(); }
    }
    return fallback;
}

fn main(): i32 {
    let f: extern C fn((const c_int*)?, c_int): c_int = first_or;
    let seven: c_int = 7;
    var got: c_int = 0;
    unsafe { got = f(null, 35) + f(&raw seven, 0); }
    if (got != 42) {
        return 1;
    }
    return 0;
}
```

## C enums and opaque types

A C enum is open: C may hand over any value of its integer type, named or not. `c enum`
declares one: named constants over an integer representation (`c_int` unless written after
`:`, like the C default). It is a distinct type, so it never mixes with plain integers or
another enum: build one with `E.from_raw(v)` or a constant `E.name` (`.name` where the type is
known), read the integer with `e.raw()`. `==`, `!=` and the flag operators `&`, `|`, `^` work
within one enum; arithmetic goes through `raw()`. An `as` conversion into or out of a c enum is
refused (`E0605`). It crosses a C signature as its integer, by value both ways.

A `match` on a c enum takes its constants as `.name` arms and always needs `_` (`E0604`): an
unnamed value is still a valid value.

```agni run expect-exit=0
module interop::status;

c enum Status: u32 { ok = 0, failed = 1, busy = 7 }
c enum Access { read = 1, write = 2 }

export C fn retry(s: Status): Status {
    match s {
        .busy => { return Status::ok; }
        _ => { return s; }
    }
}

fn main(): i32 {
    let both = Access::read | Access::write;
    if (both.raw() != 3 || retry(.busy) != Status::ok) { return 1; }
    if (retry(Status::from_raw(42)).raw() != 42) { return 2; }
    return 0;
}
```

```agni expect-error=E0604
module interop::status_match;

c enum Status { ok = 0, failed = 1 }

fn code(s: Status): i32 {
    match s {
        .ok => { return 0; }
        .failed => { return 1; }
    }
}
```

`c opaque Name;` declares a C type whose layout only its library knows (a `FILE`, a vendor
context). It has no size, fields or value: it appears only behind a pointer (`Name*`,
`const Name*`, `Name*?`), and the library's functions create, use and free it. A by-value use,
a field read, or a pointer read / write / step through it is `E0607`. A type alias
(`type Fd = c_int;`) is the same C type as what it names, in C signatures too.

```agni expect-error=E0607
module interop::handle;

c opaque Context;

fn copy(p: Context*): Context { unsafe { return p.read(); } }
```

## C globals: `extern C let` and `extern C var`

`extern C let name: T;` names a global variable that C code defines; `extern C var` names one
Agni may also write. The name is the C symbol, there is no initializer (`E0603`) and the type
must exist in C: a C scalar, `c_bool`, a raw / C fn / nullable pointer, a `c enum`,
`c struct` or `c union`, `i128`, or a fixed array of those (`E0609`). A C `const` object is an
`extern C let`.

Every read and write is `unsafe` (`E0601`): C code may change the value or synchronize on it
behind the compiler's back, and a `let` is never folded to a constant. Assigning to an
`extern C let` (or taking `&raw mut` of it) is `E0602`. No safe reference `&g` / `&mut g` can
point at C storage (`E0601`); use `&raw g` / `&raw mut g` in the `unsafe` block.

```agni
module interop::globals;

c struct Pair { a: i32; b: i32; }

extern C let lib_version: u32;
extern C var lib_counter: c_int;
extern C var lib_pair: Pair;

fn bump(): c_int {
    unsafe {
        lib_counter += 1;
        lib_pair.b = lib_pair.a;
        if (lib_version < 2) { return 0; }
        let at = &raw mut lib_counter;
        return at.read();
    }
}

fn main() {}
```

```agni expect-error=E0602
module interop::globals_ro;

extern C let lib_version: u32;

fn main() { unsafe { lib_version = 2; } }
```

Data in a DLL on Windows is reached through the DLL's import table (`__imp_name`), not by its
plain symbol: mark the declaration `@link::dllimport`. Data from a static library or an object
file stays unmarked. Other targets ignore the annotation (their linker resolves either kind).

```agni
module interop::dll_data;

@link::dllimport
extern C var dll_state: i32;

fn main() {}
```

## Symbol names and system libraries

A C declaration's name is its linker symbol. When the C name does not suit Agni (a keyword, a
clash, a better spelling), `@link::name("symbol")` names the symbol and the declaration keeps its
Agni name. It attaches to `extern C fn`, `export C fn` and `extern C let / var`; the symbol is an
ASCII C identifier (`E0603`), and two declarations of one symbol, or `main` / `crux_*`, are
`E0611`. On a plain `fn` or `let` it is `E0801`.

```agni
module interop::renamed;

@link::name("abs")
extern C fn c_absolute(x: c_int): c_int;

fn main(): i32 {
    var k: c_int = 0;
    unsafe {
        k = c_absolute(-3);
    }
    return k - 3;
}
```

A system library joins the link through the project manifest, per target name:

```toml
[target.windows-x64]
libraries = ["user32"]

[target.linux-x64]
libraries = ["m"]
```

Each entry is a bare library name: ASCII letters, digits, `_`, `.`, `+` or `-`, 1 to 128 bytes,
not starting with `-` or `.`, at most 256 per target, no repeats. The compiler links `user32.lib`
on Windows and `-lm` elsewhere, found on the SDK / toolchain search paths, unless the package's
`library-dirs` holds it (below); a linker flag or a path is refused (`PKG0001`), so a manifest
cannot smuggle options onto the link line. Only the selected target's list is used, every
package in the graph contributes, and an edit rebuilds. Only a package that names `libraries`
or `library-dirs` changes its `agni.lock` digest. `agni build FILE.agni` takes the same
names as `--link-lib=NAME` (`E0005` otherwise).

### Your own prebuilt libraries: `library-dirs`

A library your package builds or ships itself links by name too. `library-dirs` lists
directories inside the package; each name in `libraries` is looked up there first:

```toml
[target.windows-x64]
library-dirs = ["native/target/release"]
libraries = ["thoth_native", "ntdll", "userenv", "ws2_32", "dbghelp"]

[target.linux-x64]
library-dirs = ["native/target/release"]
libraries = ["thoth_native"]
```

- **What is found.** Windows: `<name>.lib`, a static library or a DLL's import library (ship the
  `.dll` beside the executable). Linux / macOS: `lib<name>.a`. The first directory holding the
  file wins; a name no directory holds stays a system library (`ntdll` above). A `lib<name>.so` /
  `.dylib` alone in a directory is refused: load a shared library with `std::dylib`, or build a
  static archive.
- **Inside the package only.** An entry is a relative path of `/`-separated segments
  (ASCII letters, digits, `_`, `.`, `+`, `-`; no `.` or `..` segment, no leading `-`), at most
  256 bytes, at most 16 per target, no repeats. At build time the directory and the file are
  resolved through every symbolic link and junction and must still lie inside the package;
  otherwise, or when the directory does not exist yet, the build stops with `PKG0001` before
  compiling. The file must be a regular file of at most 1 GiB. `check` reads none of this, so it
  passes before the library is built. One program links at most 64 library files, counting
  the archives built from `[c-source]` too; more is `PKG0001`.
- **Each package its own.** A dependency's `library-dirs` resolve against the dependency's root,
  and its libraries link into every program that uses it. A name two packages both list must
  mean the same library in each: the same file, or a system library in both. Two different
  files, or one package's own file and another's system library, stop the build with `PKG0001`
  naming both packages; rename one library.
- **Rebuilds and the lock.** The library's bytes key the link: a rebuilt library relinks the
  program (without recompiling it), and going back to the old bytes gives the old program. A
  build records each library's digest in `agni.lock` (`[[link_library]]` rows); `--locked`
  with a library that changed since is `PKG0007` (`... libraries thoth_native drifted ...`), and
  so is one the lock holds that no directory has any more (`... is locked to a library-dirs
  file ...`): it never quietly becomes a system library. Commit the lock with the library you
  ship. A CI that builds the library itself produces other bytes: run that build without
  `--locked`, or commit the built library. Because `--locked` compares the library's exact BLAKE3
  byte digest, building a staticlib across machines or directories under `--locked` requires
  byte-reproducible builds (Rust `--remap-path-prefix`, C/Clang `-ffile-prefix-map`, MSVC
  `/pathmap`, and deterministic archives). Each row names the package that links the file, so
  in a workspace (one shared lock) building one member replaces only the rows of the packages
  it builds: the other members' rows stay, a library a member stopped shipping (now a system
  library) loses its row, and a member removed from the workspace takes its rows along. An unchanged
  library is not re-read on each build: its digest is cached by file size, time and identity.
- **The C runtime (Windows).** Programs link the static C runtime (`libcmt`, the `/MT` flavour),
  so build your library for it too. A library built `/MD` (dynamic runtime) still links, but the
  executable then carries both runtimes (it imports `VCRUNTIME140.dll`); the build warns
  (`warning: ... was built for the dynamic C runtime`). The scan checks Windows/COFF `.lib`
  archives for both `/DEFAULTLIB:MSVCRT` directives and COFF object-member undefined
  (`IMAGE_SYM_UNDEFINED`) `__imp_` symbol table references to UCRT / vcruntime runtime imports
  (such as `_calloc_base`, `malloc`, `free`, `__acrt_*`, `__stdio_common_*`,
  `__C_specific_handler`, `_CxxFrameHandler3`), while ignoring Win32 DLL import libraries and
  non-CRT `__imp_` Win32/user imports (`__imp_CreateFileW`, `__imp_GetLastError`). Allocate and
  free on one side either way.

A Rust library builds as a `staticlib` with the static runtime; the names
`cargo rustc --release -- --print native-static-libs` prints, other than the C runtime ones
(`msvcrt`, `libcmt`, `/defaultlib:...`), go into `libraries` after it:

```text
# native/Cargo.toml
[lib]
crate-type = ["staticlib"]

# Windows, shell-neutral: native/.cargo/config.toml, read when cargo runs in native/
# (cargo looks for it from the current directory, not from --manifest-path)
[build]
rustflags = ["-C", "target-feature=+crt-static"]

# or, in PowerShell
$env:RUSTFLAGS = "-C target-feature=+crt-static"
cargo build --release --manifest-path native/Cargo.toml
# or, in a POSIX shell (Git Bash, MSYS2)
RUSTFLAGS="-C target-feature=+crt-static" cargo build --release --manifest-path native/Cargo.toml
```

The exports are ordinary `#[no_mangle] pub extern "C" fn`s, declared on the Agni side with
`extern C fn` (or bound with `agni bind-c` from a header); the boundary rules of
[Calling a runtime-loaded library safely](#calling-a-runtime-loaded-library-safely) apply the
same way, minus the run-time lookup.

## Loading libraries at run time: `std::dylib`

`std::dylib` loads a shared library while the program runs (plugins, optional system libraries,
loaders such as Vulkan's) and looks up its symbols. Both steps are `unsafe`: loading runs the
library's initializers, and nothing checks that a symbol has the type you name.

```agni
module interop::plugin;

import std::dylib::DylibError;
import std::dylib::Library;
import std::path::PathView;

fn add_with(path: PathView): i32 fails DylibError {
    var sum: c_int = 0;
    // SAFETY: the plugin exports `int plugin_add(int, int)`.
    unsafe {
        let lib = try Library::open(path);
        let add = try lib.symbol<extern C fn(c_int, c_int): c_int>("plugin_add");
        sum = add.get()(40, 2);
    }
    return ok(sum);
}
```

`symbol<F>` takes an `extern C fn(..)` pointer type (variadic too) or a raw pointer for a data
symbol (`c_int*`); any other `F` is `E0872`. The `Symbol` borrows its `Library`, so using it after
the library is moved or dropped is a borrow error; `get()` copies the pointer out, and keeping the
library loaded from then on is your obligation. Dropping the `Library` unloads it.

Where a library is found is fixed, so a planted file cannot be picked up by accident:

- A name with a separator must be an absolute path (`./x.so`, `lib/x.dll`, `C:x.dll` fail with
  `DylibErrorKind.relative_path`). On Windows its dependencies load from its own directory and
  System32 only.
- A bare name (`"vulkan-1.dll"`, `"libvulkan.so.1"`) loads from the system directories: Windows
  System32 only (never the current directory or `PATH`); Linux the dynamic loader's search, refused
  with `unsafe_search_path` while `LD_LIBRARY_PATH` holds an empty or relative element (glibc reads
  those as the current directory); macOS `/usr/lib` and the system frameworks.
- `Library.open_beside_exe("plugin.dll")` loads a library shipped next to the executable.

On Windows a library's own dependencies also load only from its directory and System32, for
`open` with an absolute path and for `open_beside_exe` alike (there the directory is the
executable's). Never `PATH`, the current directory or the application directory of a different
executable. A DLL built against the dynamic MSVC runtime (`vcruntime140.dll`, `msvcp140.dll`)
therefore fails to load on a machine without the Visual C++ redistributable. Build such a library
with the static C runtime (Rust `-C target-feature=+crt-static`, MSVC `/MT`) or ship its
dependencies beside it. On Linux `open` with an absolute path and `open_beside_exe` both pass an
absolute path to `dlopen`, so the library's dependencies come from the loader's search (its
`RUNPATH`, for example `$ORIGIN`, then `LD_LIBRARY_PATH`, the cache and the system directories).

When the library exists but a dependency is missing, the `missing` error names the library you
opened, not the dependency. Windows reports only "module not found" and no documented API names the
dependent DLL. To find it, list the library's imports and check each one against its directory and
System32: `dumpbin /dependents x.dll` (Visual Studio), `llvm-readobj --coff-imports x.dll` or
`llvm-objdump -p x.dll` (LLVM). On Linux `ldd ./libx.so` prints `not found` beside the missing
dependency, and `os_message` usually names it already (dlerror text).

A failure is a `DylibError`: its `kind` (`relative_path`, `unsafe_search_path`, `invalid_name` for an
empty name or one holding a NUL, `missing`, `out_of_memory`, `abi_mismatch`), the `name` asked
for, for `missing` the OS text in `os_message` and for `abi_mismatch` the two versions in
`expected` and `found`.

### Symbol tables

A library with many entry points fills a whole table at once. The table is a `reflect c struct`
whose fields are all `pub` and each an `extern C fn(..)` pointer, a raw pointer, or an optional of
either; std reads the field list from the type's `std::reflect` descriptor. Each field resolves
the symbol of its name, or the one `@link::name("sym")` names. `(move lib).load_table<T>()` keeps
the library and the table together in a `Loaded<T>`; `fns()` borrows it, so the table cannot
outlive the library. A missing optional field is null; a missing required one fails with
`missing` naming the symbol. Any other field type, a private field or a table that is not a
`reflect c struct` is `E0872`, naming the field.

```agni
module interop::table;

import std::dylib::DylibError;
import std::dylib::Library;
import std::path::PathView;

reflect c struct Plugin {
    @link::name("plugin_add")
    pub add: extern C fn(c_int, c_int): c_int;
    pub plugin_trace: (extern C fn(const c_char*): void)?;
}

fn add_with(path: PathView): i32 fails DylibError {
    // SAFETY: the plugin exports these with exactly these C types.
    unsafe {
        let lib = try Library::open(path);
        let loaded = try (move lib).load_table<Plugin>();
        let add = loaded.fns().add;
        return ok(add(40, 2));
    }
}
```

A table does not have to be written by hand. `agni bind-c --dylib-table Plugin` (or
`dylib_table = "Plugin"` in a `[c-import]` table) adds one to the generated module, with a
field of the C function's type for each function bind-c binds and `@link::name` where the Agni
name differs from the symbol:

```agni
module plugin;

pub extern C fn plugin_add(a: c_int, b: c_int): c_int;
@link::name("type")
pub extern C fn type_(match_: c_int): c_int;

/// The bound functions as a dynamic-load table: ..
pub reflect c struct Plugin {
    pub plugin_add: extern C fn(c_int, c_int): c_int;
    @link::name("type")
    pub type_: extern C fn(c_int): c_int;
}
```

Every field is required, so `load_table<plugin::Plugin>()` fails with `missing` naming the first
symbol the library lacks. For an optional entry point, copy the generated struct and make that
field optional. The functions are still bound as `extern C fn` declarations too: calling one of
those links the library at build time; the table never does. The name must be an identifier
that is not an Agni keyword or built-in type name, given once, and no other bound declaration
may take it (`E0611`). A header binds at most 65,536 functions into the table, and a symbol
longer than 1,024 bytes is left out and listed in the skip report.

`dylib::resolve_table<T>(&mut lookup)` fills the same kind of table from any resolver closure
(`fn(name: const c_char*): void*?`), such as Vulkan's `vkGetInstanceProcAddr`; keeping whatever
owns those addresses alive is the caller's obligation.

### Calling a runtime-loaded library safely

`std::dylib` finds symbols by name only: it checks no types, no sizes and no layouts. Everything
past the lookup is a contract between the two sides that the compiler cannot see, so write it
down and keep it narrow:

- **Allocate and free on the same side.** Memory the library allocates is freed by the library,
  through a function it exports for that (`buf_free`); memory the caller allocates is passed in
  and freed by the caller. The two sides may use different allocators (a Rust DLL its own, Agni
  its own), so freeing across them corrupts the heap.
- **Bound every length on both sides.** Before reading `len` bytes the library handed back, check
  `len <= cap` and `len` against a limit you chose; the library checks the lengths you pass in the
  same way. A wrong length is an out-of-bounds read, not an error.
- **No unwinding across the boundary.** A Rust export wraps its body in
  `std::panic::catch_unwind` and returns a status code; a C++ export catches every exception. A
  Rust panic that reaches an `extern "C"` boundary aborts the process (Rust 1.81 and later;
  undefined behaviour before), and a C++ exception that crosses into Agni is undefined behaviour.
- **A native abort still ends the process.** Out of memory, a segfault or `abort()` inside the
  library kill the whole program; run untrusted or crash-prone code in a separate process.
- **Handshake first.** The library exports an ABI version function and the caller checks it before
  any other call, so a stale DLL is refused instead of misread. `lib.require_abi("x_abi_version",
  3)` calls `x_abi_version` as `extern C fn(): u32` and fails with `abi_mismatch` (`expected` 3,
  `found` what the library said) on any other number, or `missing` when the library has no such
  function. Bump the number on every change to a signature or a shared record's layout.

A worked example: a library renders into a buffer it owns, `ThothBuf { ptr, len, cap }`, and
exports `thoth_buf_free` to release it.

```agni
module interop::thoth;

import std::dylib::DylibError;
import std::dylib::Library;
import std::path::PathView;

/// A byte buffer the library allocated; only `thoth_buf_free` releases it.
c struct ThothBuf {
    ptr: u8*?;
    len: usize;
    cap: usize;
}

reflect c struct Thoth {
    pub thoth_render: extern C fn(u32, ThothBuf*): c_int;
    pub thoth_buf_free: extern C fn(ThothBuf*): void;
}

const THOTH_ABI: u32 = 3;
const MAX_LEN: usize = 16 * 1024 * 1024;

/// Sums the bytes the library renders for `page`; 0 when it refuses.
fn checksum(path: PathView, page: u32): u64 fails DylibError {
    var sum: u64 = 0;
    // SAFETY: the library exports these symbols with exactly these C types and ThothBuf's
    // layout, and no export unwinds or panics across the boundary (each returns a status).
    unsafe {
        let lib = try Library::open(path);
        try lib.require_abi("thoth_abi_version", THOTH_ABI);
        let loaded = try (move lib).load_table<Thoth>();
        let thoth = loaded.fns();
        var buf = ThothBuf { ptr: null, len: 0, cap: 0 };
        if (thoth.thoth_render(page, &raw mut buf) != 0) {
            return ok(0);
        }
        if let p = buf.ptr {
            if (buf.len <= buf.cap && buf.len <= MAX_LEN) {
                var i: usize = 0;
                while (i < buf.len) {
                    sum = sum + (p.add(i).read() as u64);
                    i = i + 1;
                }
            }
        }
        thoth.thoth_buf_free(&raw mut buf);
    }
    return ok(sum);
}
```

`require_abi` runs before the table is loaded, so a library from another release fails with
`abi_mismatch` (both numbers in the error) before any record crosses. Table fields are called in
place (`thoth.thoth_render(..)`). `loaded` stays in scope until the last call, so the library
stays loaded; the buffer is freed by the library whether or not its contents passed the bounds
check.

On the Rust side the matching exports look like this (sketch):

```text
#[repr(C)] pub struct ThothBuf { ptr: *mut u8, len: usize, cap: usize }

#[no_mangle] pub extern "C" fn thoth_abi_version() -> u32 { 3 }

#[no_mangle] pub extern "C" fn thoth_render(page: u32, out: *mut ThothBuf) -> c_int {
    std::panic::catch_unwind(|| { /* fill a Vec<u8>, leak it into *out */ 0 }).unwrap_or(-1)
}

#[no_mangle] pub extern "C" fn thoth_buf_free(buf: *mut ThothBuf) {
    /* rebuild the Vec from ptr / len / cap and drop it; null ptr = nothing to do */
}
```

### Wrapping a C API behind a safe one

The rules above hold for a linked C library (`extern C fn`, `library-dirs`, `[c-import]`) as much
as for a loaded one. Keep every `unsafe` block inside one small wrapper module and give the rest
of the program a safe API whose types carry the contract:

- **One owner per C resource.** A struct holds the handle; its `drop fn` calls the library's free
  function, so the resource is released exactly once and never used after. Do not hand the raw
  handle out.
- **Check inputs before the call, outputs after.** Pass a slice as its pointer and its own length,
  never a length from elsewhere; check ranges the C side does not (`level` below). Treat every
  length, count and index the library returns as untrusted: compare it with the buffer you gave
  it before using it.
- **Status codes become errors.** Turn each C status into a `fails E` result with an Agni error
  type; never return a C status or a null pointer to safe code.
- **Copy out what C owns.** A pointer into the library's memory is valid only as long as the
  library says; copy the bytes into an Agni value (or return a view tied to the owner with
  `from self`) before the owner can free them.
- **No panic across the boundary.** An `export C fn` handed to C as a callback must not panic:
  prove it with `--deny-panic-from` and return a status instead.
- **Write the threading rule down.** Whether a handle may be used from two threads is the
  library's rule, not the compiler's; state it on the wrapper type.

```agni
module interop::codec;

/// The library's encoder state; only `codec_free` releases it.
c opaque Codec;

extern C fn codec_new(level: c_int): Codec*?;
extern C fn codec_free(codec: Codec*);
// Writes at most `cap` bytes to `out`; returns the count written, or < 0 on bad input.
extern C fn codec_encode(codec: Codec*, input: const u8*, len: usize, out: u8*, cap: usize): isize;

/// Why the codec failed.
pub enum CodecError {
    bad_level,
    create_failed,
    rejected,
    broken_contract,
}

/// One C codec, freed exactly once when dropped. Not for use from two threads at once
/// (the library's rule).
pub struct Encoder {
    raw: Codec*;
}

drop fn Encoder(self: &mut Encoder) {
    // SAFETY: `raw` came from codec_new and is freed only here.
    unsafe {
        codec_free(self.raw);
    }
}

/// A new encoder at `level` (0 to 9).
pub fn Encoder::new(level: i32): Encoder fails CodecError {
    if (level < 0 || level > 9) {
        return err(CodecError::bad_level);
    }
    // SAFETY: codec_new takes any level in 0..=9 and returns null on failure.
    unsafe {
        if let raw = codec_new(level as c_int) {
            return ok(Encoder { raw: raw });
        }
    }
    return err(CodecError::create_failed);
}

/// Encodes `input` into `out`; returns how many bytes of `out` hold the result.
pub mut fn Encoder.encode(input: Slice<u8>, out: SliceMut<u8>): usize fails CodecError {
    var written: isize = 0;
    // SAFETY: each pointer travels with its own slice's length; `raw` is live (owned by self).
    unsafe {
        written = codec_encode(self.raw, input.as_ptr(), input.len(), out.as_mut_ptr(), out.len());
    }
    if (written < 0) {
        return err(CodecError::rejected);
    }
    if (written as usize > out.len()) {
        return err(CodecError::broken_contract); // never trust a returned length
    }
    return ok(written as usize);
}
```

## Binding a C header: `agni bind-c`

`agni bind-c` reads a C header through libclang and writes an Agni module of bindings:

```text
agni bind-c --header include/shapes.h --module shapes --target windows-x64 --out src/shapes.agni
```

Functions become `pub extern C fn`, structs `pub c struct` (fields `pub`), typedefs `pub type`, and
C scalars the `c_*` types below (`size_t` -> `c_size`, `uint32_t` -> `u32`). A pointer in a function
signature is nullable (`c_int*?`, `(const c_char*)?`) because C may pass or return `NULL`; a struct
field keeps `T*`. A C name that is an Agni keyword gets a trailing `_` and keeps its symbol:
`int type(int);` becomes `@link::name("type") pub extern C fn type_(..)`.

The other C kinds map as follows:

| C | Agni |
|---|---|
| `enum E { A, B = 7 };` | `pub c enum E: c_int { A = 0, B = 7 }` (the target's enum integer type) |
| `enum { N = 4 };` (no name) | `pub const N: c_int = 4;` |
| `union U { .. };` | `pub c union U { .. }` |
| `struct T;` used only through `T*` | `pub c opaque T;` (pointer-only) |
| `typedef int (*cb)(int);` | `pub type cb = extern C fn(c_int): c_int;` (`cb?` in signatures) |
| `unsigned a : 3;` | `@layout::bits(3) pub a: c_uint;` |
| `float __attribute__((ext_vector_type(4)))` | `f32x4` (a vector of 64-512 bits; others not bound) |
| `VK_DEFINE_NON_DISPATCHABLE_HANDLE(VkBuffer)` | `pub distinct VkBuffer: u64;` |
| `#define MAX 64` / `#define SCALE 2.5` | `pub const MAX: c_int = 64;` / `pub const SCALE: f64 = 2.5;` |

A `distinct` over an integer crosses a C signature as that integer: build a handle with
`VkBuffer.from_repr(v)`, read it with `h.repr()`. A macro is bound when clang evaluates its body to
an integer or a finite floating constant, with the C type of that value; function-like macros and
macros that expand to strings, types or anything else are listed with `E0606`; empty macros (include
guards, flags) are ignored. What cannot be bound (variadic functions, `long double`, globals,
unnamed padding bit-fields, packed unions) is listed in a `// Not bound:` comment at the
end of the file.

The header is untrusted input. No default include path is searched: every file it opens must lie
under the header's own directory, an `--include DIR` or the `--sysroot DIR`, else nothing is
written. `--define NAME[=VALUE]` sets macros. Two C names that land on one Agni name (a
`struct stat` beside a function `stat`) are `E0611`. The file named by `--out` and its manifest are
the only writes. To override the configured libclang, set `AGNI_LIBCLANG` to the absolute
path of the library. `agni bind-c` loads it when generating bindings.

### Manifest, skip report and cache

Beside `shapes.agni` bind-c writes `shapes.bind-c.toml` (`schema_version = 1`). It lists every header
the parse opened (include root index, relative path, BLAKE3 digest), the cache key, a digest of the
output and one `[[item]]` per bound item: where it came from (`origin`), `linkage` / `conv` /
`ownership = "unknown"` for functions, `size` / `align` / field `offset_bits` for records, and the
`nullability` of each C pointer (`nonnull` / `nullable` from `_Nonnull` / `_Nullable`, else
`unspecified`). Every declaration not bound is a `[[skipped]]` entry and a
`warning: bind-c: not bound: <kind> <name>: <reason>` line on stderr (macros: `E0606`).

Running the same command again re-reads the listed headers; when the key (generator version,
target, module, include roots, defines, the libclang file and every header's bytes) and the output
are unchanged it prints `bind-c: shapes.agni is up to date`, repeats the skip report and does not load
libclang. Any change regenerates. The manifest is treated as untrusted: a malformed one is reported
(`warning: bind-c: ignoring shapes.bind-c.toml: <reason>`) and rewritten.

### Binding a real SDK

SDK and C runtime directories that a header includes but that you do not want bound go in
`--system-include DIR`: they are searched like the sysroot and trusted, yet nothing in them becomes
a binding unless the bound header uses one of its types.

bind-c runs clang with `-nostdinc`, so clang's own headers (`<stddef.h>`, `<stdint.h>`, which
`vulkan_core.h` includes through `vk_platform.h`) must be named too: pass
`--system-include "<clang resource dir>/include"`, where the resource dir is the output of
`clang -print-resource-dir`. Without it the bind fails with a file-not-found error.

```text
agni bind-c --header "%VULKAN_SDK%/Include/vulkan/vulkan_core.h" --module vk ^
    --include "%VULKAN_SDK%/Include" ^
    --system-include "<clang resource dir>/include" --target windows-x64 --out src/vk.agni
agni bind-c --header "<Windows Kits>/Include/<ver>/um/Windows.h" --module win ^
    --define WIN32_LEAN_AND_MEAN --define UNICODE ^
    --include "<Windows Kits>/Include/<ver>/um" --include "<Windows Kits>/Include/<ver>/shared" ^
    --system-include "<Windows Kits>/Include/<ver>/ucrt" --system-include "<MSVC>/include" ^
    --system-include "<clang resource dir>/include" --target windows-x64 --out src/win.agni
```

`vulkan_core.h` gives about 5,000 items in 1 s; lean `Windows.h` about 24,000 in 7 s, with ~4,000
skips (function-like and string macros, non-const globals). A `static const`
global with a constant initializer (Vulkan's 64-bit flag bits) becomes a `pub const`. An array
parameter (`const float blendConstants[4]`) is a nullable pointer to its element, as in C. A
record whose clang layout needs `__declspec(align)` / `#pragma pack` gets `@layout::align(N)` /
`@layout::packed(N)`; a C11 anonymous member (`union { .. };`) becomes a field
`anonymous` (`anonymous1`, ..) of a generated record `Outer_0` (`Outer_1`, ..), and a field of an
unnamed record type (`struct { .. } inner;`) a record `Outer_inner`; a record bind-c cannot reproduce byte for
byte (a hidden aligned member, a packed union) is skipped, never bound with a wrong layout. Each binding module owns its copy of a
shared C type: `vk::HWND__` and `win::HWND__` are different Agni types.

### Escape hatch in `agni.toml`: `[c-import.<name>]`

For explicit bind-c tables and vendoring (`vendor/c-import/`), a project can also declare named `[c-import.<name>]` entries instead of `[c-interop]`:

```toml
[c-import.vk]
header = "c/vk.h"                      # inside the package
include = ["${VULKAN_SDK}/Include"]    # bound roots
system_include = []                    # trusted, not bound
define = ["VK_NO_PROTOTYPES"]
clang_builtins = true                  # libclang's own stddef.h / stdint.h
```

Source imports it as `import c::vk;` (`module = "vk::raw"` picks another path). `agni build` /
`run` / `test` run bind-c into `.agni/c-import/` when an input changed and leave libclang unloaded
otherwise; `agni check` and the editor only read that cache and report `PKG0002` (run a build)
when it is empty. An `include` or `system_include` entry is a package path, `${NAME}` or `${NAME}/sub`: the
environment variable must hold an absolute path, `sub` may not contain `..`, and the resolved
directory (links followed) must stay inside the variable's value.

Each build records the table in `agni.lock` (`[[c_import]]`: generator version, digest of the
package's own headers, digest of the generated `.agni`, per target). `agni build --locked` fails
with `PKG0007 [c-import.vk] drifted from agni.lock (headers)` (or `generator` / `output`) instead of
updating it, so CI catches a header edit nobody rebuilt. Any byte change counts, a comment too
(line ends do not: CRLF and LF checkouts digest the same). `agni check --locked` holds the cache
to the same rows without running bind-c.

`agni bind-c --vendor` generates every table and copies each `.agni` and its manifest under
`vendor/c-import/`. From then on that module root is read from `vendor/`: builds, checks and the
editor never run bind-c and need no libclang. Re-run `agni bind-c --vendor` after a header change.
The headers are still compared with the digests the vendored manifest recorded: after an edit,
`agni build --locked` and `agni check --locked` fail with
`PKG0007 [c-import.vk] drifted from agni.lock (headers): a header changed since it was vendored`,
and a build without `--locked` warns and keeps using the vendored output as it is. The table's
options are compared too: the vendored manifest records a digest of the `bind-c` options (target,
module, header and include paths relative to the package or to their `${NAME}` root, `define`s,
`clang_builtins`, `dylib_table`), so a
`define` added or a `header` switched in `agni.toml` after vendoring fails the same way with
`(options)` (a define can change a struct's layout without touching a header byte). A vendored
manifest written before this check existed has no options digest and is held to its headers only
(a build without `--locked` warns; re-run `agni bind-c --vendor`). Header bytes outside the
package (an SDK or other `${NAME}` root) are not checked for vendored tables: they differ per
machine. For a table built into the cache, `agni check --locked` compares the options too and
fails with `(options)` and the hint `run agni build` after an `agni.toml` edit not yet built.
`--locked` reports an edited vendored `.agni` as drifted output.

Agni reads `agni.toml`, records dependencies in `agni.lock`, and keeps project state in
`.agni/`. Generated bindings live in `.agni/c-import/` and the default build directory is
`.agni/build/`.

bind-c gives libclang 600 s per header (`--timeout SECONDS` on the command line); a header that
never finishes parsing is an error, not a hang.

## C scalar types

| Agni | C | Width |
|---|---|---|
| `c_char`, `c_schar`, `c_uchar` | `char`, `signed char`, `unsigned char` | 8 (plain `char` signed on x86_64) |
| `c_short`, `c_ushort` | `short`, `unsigned short` | 16 |
| `c_int`, `c_uint` | `int`, `unsigned int` | 32 |
| `c_long`, `c_ulong` | `long`, `unsigned long` | 32 on Windows, 64 on Linux / macOS |
| `c_longlong`, `c_ulonglong` | `long long`, `unsigned long long` | 64 |
| `c_size`, `c_ptrdiff` | `size_t`, `ptrdiff_t` | pointer width |
| `c_bool` | `_Bool` | 0 / 1 |

Each is the fixed-width type of the target (`c_long` is `i32` on Windows), so arithmetic and
literals work as on that type. Fixed-width numbers (`i8` .. `u64`, `f32`, `f64`) and raw pointers
(`T*`, `const T*`) are C elements too.

`i128` / `u128` are C's `__int128` / `unsigned __int128` (16-byte aligned). On x86_64 Windows
a 128-bit parameter passes as a pointer to a caller copy and a 128-bit result comes back in XMM0,
as clang does; on x86_64 Linux / macOS both travel in a pair of integer registers.

A C signature rejects native `bool`, `char`, native enums and structs,
views, references, arrays by value and `fails` results (`E0609`).
Use a `c_bool`, a `c struct`, a raw pointer or a status result with an
out pointer as appropriate. The optional types that cross this boundary
are nullable raw pointers (`T*?`) and nullable C function pointers.

```agni expect-error=E0609
module interop::native_bool;

export C fn ready(): bool {
    return true;
}

fn main() {}
```

## Records by value: `c struct` and `c union`

A `c struct` or `c union` (target C layout, including `@layout::packed`, `@layout::bits` and
`@layout::align` records) passes and returns by value exactly as the C compiler does it.
On x86_64 Windows (MSVC x64 convention) a record of 1, 2, 4 or 8 bytes travels in one integer
register; any other size passes as a pointer to a copy the caller makes, and such a result is
written through a hidden pointer the caller supplies. Float-only records also use the integer
registers there.

On x86_64 Linux and macOS (System V convention) a record of at most 16 bytes is split into
eightbytes: one holding only `f32` / `f64` goes in an SSE register, any other in an integer
register, so `{ x: f32, n: i32 }` is one integer register and `{ a: f64, b: i64 }` is one of
each. Larger records, records with a misaligned field, and records that no longer fit in the
free registers (six integer, eight SSE) are copied onto the stack; a large result is written
through a hidden pointer. Every shape is checked against clang-compiled C in both directions
on Windows and Linux.

```agni ignore
module interop::point;

c struct Point {
    x: i32;
    y: i32;
}

extern C fn point_add(a: Point, b: Point): Point;

export C fn point_flip(p: Point): Point {
    return { x: p.y, y: p.x };
}
```

On ARM64 (Linux, macOS and Windows, the AAPCS64 convention) a record of one to four members of
the same floating-point type (`f16`, `bf16`, `f32`, `f64`, mixing `f16` and `bf16` is allowed)
or the same 8- or 16-byte `Simd` size, with no padding, travels in that many vector registers
(`v0`-`v7`). Any other record of at most 16 bytes uses one or two integer registers (a
16-byte-aligned one an even pair, like `i128`); a larger record passes as a pointer to a caller
copy and comes back through a hidden pointer (`x8`). The IR of every shape is checked against
clang on all three ARM64 targets.

On x86-64, pass a record holding `f16` or `bf16` by pointer.
The same rule applies to a record holding a `Simd` on x86-64 Linux
and macOS. Passing these records by value gives `E0609`.

## Coming from C, C++, and Rust

| Concept | C / C++ | Rust | Agni |
|---|---|---|---|
| Import a C header | `#include "foo.h"` | `bindgen` build script | `import c "foo.h" as foo;` (`[c-interop]`) or `agni bind-c` |
| Foreign function | `extern "C" int f(int);` | `extern "C" { fn f(x: c_int) -> c_int; }` | `extern C fn f(x: c_int): c_int;` |
| Exported C function | `extern "C" int g(...) { ... }` | `#[no_mangle] pub extern "C" fn g(...)` | `export C fn g(...)` (with `--emit-header`) |
| C-layout struct / union | `struct S` / `union U` | `#[repr(C)] struct S` / `union U` | `c struct S` / `c union U` |
| Open C enum | `enum E` | `type E = c_int;` + constants | `c enum E: c_int { ... }` (`match` requires `_`) |
| Opaque handle | `typedef struct O O;` | `#[repr(C)] struct O { _priv: [u8; 0] }` | `c opaque O;` (pointer-only) |
| NUL-terminated string | `"hello"` (`const char*`) | `c"hello"` / `CStr` / `CString` | `c"hello"` (`CStr`) / `w"hello"` (`WStr`) / `CString` / `WString` |
| Nullable C pointer | `T*` (implicitly nullable) | `Option<NonNull<T>>` / `*mut T` | `T*?` (single pointer word; unwrap with `if let`) |
| Dynamic library load | `dlopen` / `LoadLibraryW` | `libloading::Library` | `std::dylib::Library` + `load_table<T>` |

Unlike C++, where `#include` pastes declarations directly into your global namespace and inherits preprocessor macro pitfalls, `import c "foo.h" as foo;` namespaces every imported C symbol under `foo::` and caches typed bindings per target. Unlike Rust's `#[repr(C)] enum`, where receiving an unknown discriminant from C is immediate undefined behavior, Agni's `c enum` is explicitly open (`E.from_raw(v)` / `_` arm required).

## Counter-Intuitive Behavior & Watch-Outs

1. **NUL bytes in C strings: compile-time `E0010` vs runtime `NulError` vs `Bstr`.**
   Both `c"a\0b"` and `w"a\0b"` are rejected at lex/decode time with `E0010` because C functions stop reading at the first NUL. Dynamic `CString.from(text)` and `WString.from(text)` inspect `text` at runtime and return `NulError { position }` on any interior zero. If you genuinely need length-prefixed UTF-16 with embedded NULs (for Windows COM), use `std::os::windows::bstr::Bstr` ([chapter 25](25-native-interop.md#strings-bstr)) or pass a `(ptr, len)` slice pair.
2. **`c_bool` vs `bool` in C signatures (`E0609`).**
   Inside Agni expressions, `c_bool` resolves to `bool`, so `true`, `false`, and `if` conditions work identically on `c_bool` values. At the C signature boundary (`extern C fn`, `export C fn`, `extern C fn(...)`, `c struct`), the checker inspects the written type spelling and rejects `bool` with `E0609` while accepting `c_bool`. Always spell the C boundary type `c_bool` directly—do not hide native `bool` behind a `type` alias.
3. **`c_char` signedness and `c_long` width vary across targets.**
   `c_char` is **unsigned** (`u8`) on `linux-arm64` and **signed** (`i8`) on `windows-x64`, `windows-arm64`, `linux-x64`, `macos-x64`, and `macos-arm64`. Likewise, `c_long` / `c_ulong` is 32-bit on Windows (LLP64, including `windows-arm64`) and 64-bit on Linux and macOS (LP64). Use `c_schar` / `c_uchar` or fixed-width `i32` / `i64` whenever signedness or bit width matters.
4. **Struct padding, `@layout::packed(N)`, and bitfield rules differ between MSVC and Itanium.**
   - **Zero-size records:** A zero-size `c struct` (or empty record) fails with `E0609` if passed or returned by value in C; `--emit-header` emits it as an opaque forward declaration (`typedef struct S S;`).
   - **`@layout::packed(N)` + field `@layout::align(M)`:** On Itanium targets (`linux-*`, `macos-*`, matching `#pragma pack(N)`), the pack value caps the field's raised alignment (`min(max(natural, M), N)`). On MSVC (`windows-*`), `@layout::align(M)` overrides the pack cap (`max(min(natural, N), M)`).
   - **Bitfields (`@layout::bits(W)`):** On MSVC (`windows-*`), bitfields never straddle storage units and only share a unit with consecutive bitfields of the *same* declared field size. On Itanium (`linux-*`, `macos-*`), bitfields pack across bits up to the unit alignment (and straddle units when `@layout::packed` is present). Neither packed records nor bitfields can be emitted by `--emit-header` (`E0614`).
   - **`--emit-header` type-name collisions:** `--emit-header` strips module prefixes (`pkg::mod::State` -> `State`), so two exported types with the same leaf name across different modules fail with `E0614`. Also, `c enum` constants outside signed 32-bit `int` are emitted as `#define Name_member ((Name)...)ULL` macros because C `enum` constants have type `int`.
5. **Generic `c struct` declarations must stay behind pointers.**
   A generic `c struct` (such as `std::os::windows::com::Object<V, T>`) can be declared and referenced via `Pair<T>*` pointers, but passing or returning an instantiated generic `c struct` by value across a C signature fails with `E0609`.
6. **`c union` requires `unsafe { }` on every member access.**
   Because the compiler does not track which union member was last written, reading, writing, or taking a field reference of a `c union` outside `unsafe { }` is an error (`E0612`).
7. **Other C-boundary rules at a glance:**

| Code | Rule / Limitation | What to do |
|---|---|---|
| `E0610` | `export C let` / `export C var` (Agni-defined global storage exported to C) is unimplemented | Export `export C fn` accessor/setter functions instead |
| `E0864` | Hot-reload state passed across `std::dylib::reload` must satisfy `ReloadSafe` | Keep non-reloadable OS/borrowed handles out of reload state |
| `E0881` | `extern` or `export C` functions cannot take `std::source::Caller` | Capture caller info in a native Agni wrapper before calling C |

```agni run expect-exit=0
module interop::watchouts;

import std::memory::core as mem;

c enum Flags: u32 {
    read = 1,
    write = 2,
}

c union WordBytes {
    word: u32;
    bytes: u8[4];
}

c struct Padded {
    tag: u8;
    val: u32;
}

export C fn flag_or(a: Flags, b: Flags, ok_flag: c_bool): c_int {
    if (!ok_flag) {
        return -1;
    }
    let combined = a | b;
    return combined.raw() as c_int;
}

fn main(): i32 {
    let rc = flag_or(Flags::read, Flags::write, true);
    if (rc != 3) {
        return 1;
    }
    var wb = WordBytes { word: 0x01020304 };
    var first_byte: u8 = 0;
    // SAFETY: `wb` was initialized with `word` and all 4 bytes of `u8[4]` are initialized.
    unsafe {
        first_byte = wb.bytes[0];
    }
    if (first_byte != 1 && first_byte != 4) {
        return 2;
    }
    if (mem::size_of<Padded>() != 8 || mem::offset_of<Padded>(.val) != 4) {
        return 3;
    }
    return 0;
}
```
