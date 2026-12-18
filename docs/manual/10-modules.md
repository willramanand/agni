# Modules, `pub` and imports

Every Crux file is one module. A module's path is its place below the module root: `shapes::geometry` lives in
`shapes/geometry.agni`. There are no header files and no textual includes (unlike C), and no `mod` tree to
declare (unlike Rust): an `import` finds the file, and only items marked `pub` are visible outside it.

## Mental Model

Think of a Crux program's modules as a directory-mapped filing cabinet where every `.agni` file is both a namespace and a privacy boundary:

1. **Identity header**: Every file starts with `module <path>;`.
   - For the **entry file** passed to `agnic run` / `agnic build` (or `[package].entry` in `agni.toml`), that module name is freely chosen (for example `module main;` or `module app::demo;`), as long as it does not start with the reserved `std` root (`E0116`).
   - For every **imported file**, the declared `module` name must match its file path relative to the module root (`shapes/geometry.agni` must declare `module shapes::geometry;`).
2. **Explicit imports**: An `import a::b;` statement tells the compiler where to look (`<root>/a/b.agni`, or inside a dependency package if `a` is a dependency alias) and binds `b` locally in the current file. Nothing from another file enters scope automatically, and writing an unimported full path like `shapes::geometry::unit` is always an error (`E0110`).
3. **Three-tier visibility**: Every top-level declaration and struct field defaults to **module-private**. Adding `pub(pkg)` opens it to every module in the same package; adding `pub` opens it to external packages and downstream dependents.
4. **Module root**: Single-command builds (`agnic run main.agni`) anchor the module root at `main.agni`'s directory (unless `--module-root DIR` overrides it); manifest builds (`agni.toml`) anchor it at the package's source root (`src/` when `entry = "src/main.agni"`).

## Why This Design

- **One file = one module (no headers, no `mod` declarations)**: C/C++ header files duplicate declarations across `.h` and `.c`/`.cpp` and leak preprocessor state across `#include` order. Rust splits directory mapping (`mod foo;`) from name binding (`use foo;`), which frequently confuses newcomers. Crux merges file layout and module identity: the filesystem path *is* the module tree, and `import` both loads the dependency edge and binds the local name.
- **No glob (`import a::*;`) or whole-module `pub import` re-exports**: Glob imports hide where identifiers come from and can silently break or shadow local names when an upstream module adds a new `pub` item. Explicit item imports and named `pub import` facades keep every symbol's origin obvious and let the incremental build cache track item-level dependencies rather than rebuilding every importer whenever a facade touches an unrelated item.
- **Private struct fields by default**: Even on a `pub struct`, fields are private unless marked `pub` or `pub(pkg)`. This forces callers through constructor functions (`shapes::geometry::square`) so modules can uphold invariants without worrying about external code forging `{ ... }` literals.
- **Acyclic module graph**: Forbidding import cycles guarantees deterministic symbol resolution and type checking order, simplifies incremental caching, and avoids the initialization-order fiascos common in C++ translation units.
- **Reserved `std` prefix (`E0116`)**: `std::...` always resolves to the shipped standard library. Rejecting local `std/` directories and `std` dependency aliases prevents accidental or malicious shadowing of standard library modules.

## Coming from C / C++ / Rust

| Concept | C / C++ | Rust | Crux |
|---|---|---|---|
| Compilation / namespace unit | `.c`/`.cpp` translation unit + `.h` headers (or C++20 `export module`) | Crate + `mod foo;` tree inside `lib.rs`/`main.rs` | One `.agni` file = one module (`module a::b;`) |
| Pulling in another unit | `#include "a/b.h"` (textual) or `import a.b;` (C++20) | `mod b;` (declare) + `use crate::a::b;` (bind) | `import a::b;` (loads file & binds `b`) |
| Default visibility | Global linkage unless `static` / anonymous `namespace` | Private to module (and child modules!) | Private to module only |
| Package-wide visibility | Header split / `internal` conventions | `pub(crate)` | `pub(pkg)` |
| Struct field defaults | Public in C `struct` / C++ `struct`; private in `class` | Private by default, even inside `pub struct` | Private by default, even inside `pub struct` |
| Wildcard / glob imports | `using namespace x;` | `use a::*;` | Disallowed (`E0003`); use `import a::{X, Y};` |
| Re-exports | `#include` forwarding / `export import` | `pub use a::X;` (and `pub use a::*;`) | `pub import a::X;` (individual items only) |

## A module and its importer

```crux file=shapes/geometry.agni
module shapes::geometry;

pub const unit: i32 = 1;

pub struct Size {
    pub width: i32;
    pub height: i32;
    id: i32;
}

pub fn square(side: i32): Size {
    return { width: side, height: side, id: unit };
}

pub fn area(size: &Size): i32 {
    return size.width * size.height;
}

fn checksum(size: &Size): i32 {
    return size.id;
}
```

```crux run expect-exit=14 file=main.agni
module modules::app;

import shapes::geometry;
import shapes::geometry::Size;
import shapes::geometry::area as measure;
import shapes::geometry as geo;

fn main(): i32 {
    let size: Size = geometry::square(3);
    let other = geo::square(2);
    return measure(&size) + geo::area(&other) + geometry::unit;
}
```

- `module a::b;` is the first line of every file. The importer's own name is free; an imported file must
  declare the path it was found at.
- `import shapes::geometry;` binds the last segment, `geometry`, as a module name: its items are
  `geometry::square`, `geometry::unit`.
- `import shapes::geometry::Size;` imports one item (a type, function or constant) under its own name.
- `as` renames either form: `import shapes::geometry as geo;`, `import shapes::geometry::area as measure;`.
- Imports are explicit. A full path that was never imported (`shapes::geometry::unit` with no `import`) is
  `E0110`, and so is an import with no file behind it.
- Here `main.agni` sits at the module root. `cruxc run main.agni` uses the entry file's directory as the root;
  `--module-root DIR` names another one (chapter 2).

### Grouped imports

Several imports that share a path prefix can be written once, with the names in braces (Rust's `use a::{..}`):

```crux file=shapes/geometry.agni
module shapes::geometry;

pub const unit: i32 = 1;

pub struct Size {
    pub width: i32;
    pub height: i32;
}

pub fn square(side: i32): Size {
    return { width: side, height: side };
}

pub fn area(size: &Size): i32 {
    return size.width * size.height;
}
```

```crux run expect-exit=10 file=main.agni
module modules::grouped;

import shapes::{geometry, geometry::{Size, area as measure, unit}};

fn main(): i32 {
    let size: Size = geometry::square(3);
    return measure(&size) + unit;
}
```

- `import a::{X, b::Y as Z};` means exactly `import a::X; import a::b::Y as Z;`: each name in the group is
  one ordinary import (module or item, `as` allowed), groups nest, and a trailing comma is fine. `pub import`
  and `@target::..` apply to every name in the group.
- An empty group (`a::{}`) and a glob (`a::*`) are `E0003`; a name listed twice is the `E0101` of any two
  imports binding one name.
- `crux fmt` keeps the group as written (no sorting): on one line when it fits, else one item per line.

### Unused imports

`cruxc check --lint` and the editor warn `W0922` on an `import` whose name the module never uses; the
quick fix removes a flat import or an unused name and its separator in a group. For example,
`import std::string::{String, StringView};` becomes `import std::string::{StringView};` when
only `StringView` is named. The warning still points to `String`. Adjacent fixes preserve a named
member, including its alias. If a comment, nested group boundary or lack of a named member
prevents a safe edit, remove the unused name by hand. Builds never run this lint.

- A `pub import` is a re-export, never unused.
- An import counts as used when its name appears anywhere after the imports, including comments, doc links
  and inactive `@target` blocks, so code for another target keeps its imports.
- An import that a method call resolves through (a `T impl I;` statement and its methods in that module)
  counts as used, and so does a module import of a module with `export` functions (the import links them).

## Visibility

`pub` works per item and per field. Without it, a function, type, constant or field is private to its module.
Struct fields are private by default even in a `pub struct`, so a module can hand out values whose insides
only it can touch: `Size.id` above is readable inside `shapes::geometry`, never outside.

Using a private item from another module is `E0111`:

```crux file=shapes/geometry.agni
module shapes::geometry;

pub struct Size {
    pub width: i32;
    id: i32;
}

pub fn square(side: i32): Size {
    return { width: side, id: 7 };
}
```

```crux expect-error=E0111 file=main.agni
module modules::private_field;

import shapes::geometry;

fn main(): i32 {
    let size = geometry::square(3);
    return size.id;
}
```

A private field also means other modules cannot build the struct with `{ ... }` (also `E0111`): they call a
`pub fn` the owning module provides (`square` here), the way a Rust module hides fields behind a constructor.

### Package visibility

`pub(pkg)` sits between private and `pub`: the item, method or struct field is visible to every module of
its own package and to no other package (like Rust's `pub(crate)` or C#'s `internal`). Helpers that several
modules of a library share stay out of its public API without one giant module.

```crux file=shapes/parts.agni
module shapes::parts;

pub(pkg) fn double(x: i32): i32 {
    return x * 2;
}

pub struct Box {
    pub(pkg) raw: i32;
}
```

```crux run expect-exit=6 file=main.agni
module modules::package_items;

import shapes::parts::double;
import shapes::parts;

fn main(): i32 {
    let b = parts::Box { raw: 3 };
    return double(b.raw);
}
```

- From another package, naming a `pub(pkg)` item (import or qualified path), field or method is `E0111`.
- A `pub import` cannot re-export a `pub(pkg)` item (`E0111`): it would leak it to other packages.
- `pub(pkg)` works on top-level declarations, methods and struct fields; on an enum payload field it is
  `E0003`. A program built without a source plan is one package.

## Re-exports

A plain `import` is private to the importing module: its importers never see the name. `pub import` makes a
module a facade that re-exports another module's `pub` item:

```crux file=shapes/geometry.agni
module shapes::geometry;

pub struct Size {
    pub width: i32;
}

pub fn square(side: i32): Size {
    return { width: side };
}
```

```crux file=shapes.agni
module shapes;

pub import shapes::geometry::Size;
pub import shapes::geometry::square;
```

```crux run expect-exit=5 file=main.agni
module modules::facade;

import shapes;
import shapes::square;
import shapes::geometry;

fn width(size: geometry::Size): i32 {
    return size.width;
}

fn main(): i32 {
    let size: shapes::Size = square(2);
    return width(move size) + shapes::square(3).width;
}
```

- A re-export is the original declaration, never a copy: `shapes::Size` and `geometry::Size` are one type,
  and go-to-definition, hover and rename land on `shapes/geometry.agni`.
- Only `pub` items re-export (`E0111` otherwise). Importing through a facade a name it imported without
  `pub` is `E0110`. Re-export the individual items your callers need.
- The build cache keys an importer on the module that defines each item it imports, not on the facade, so
  editing an item it never uses does not rebuild it.
- `std::memory` is such a facade: `Heap`, `Layout`, `Allocator` and the rest live in `std::memory::core`,
  `AllocRef` in `std::memory::alloc_ref`, and `import std::memory::AllocRef;` names them all.

## The path must match the file

An imported file that declares a different module than its path says is `E0112`:

```crux file=shapes/geometry.agni
module shapes::geometric;

pub fn side(): i32 {
    return 2;
}
```

```crux expect-error=E0112 file=main.agni
module modules::mismatch;

import shapes::geometry;

fn main(): i32 {
    return geometry::side();
}
```

The first module component `std` belongs to the shipped standard library. Declaring
`module std;` or `module std::tools;` in a local file produces `E0116`, even in a
standalone entry file. Use a project root such as `module app::tools;` and keep
imports aligned with the file layout. A path such as `app::std` is valid.
The `--std-root` option chooses documentation checks only. Explicit source plans
must also avoid `std` as a package ID or dependency alias (`E0005`).
Package manifests and `agni add` reject the dependency alias `std` with
`PKG0004`. Other aliases such as `stdlib` remain valid.

The compiler reports `E0113` for a dependency alias that clashes with a local
module and `E0114` when a module resolves outside the declared root. See chapter 13
for the full list.

## Packages

A `agni` project (chapter 2) uses `agni.toml` and `agni.lock` (legacy `crux` / `crux.toml` / `crux.lock`
projects remain supported). A project can depend on another package; dependencies are declared in
`agni.toml` and imported by alias like a module, exposing the entry file's `pub` items:

```text
# vortex-packer/crux.toml
[package]
name = "vortex-packer"
version = "0.1.0"
entry = "src/main.agni"

[dependencies]
vortex_common = { path = "../vortex-common", version = "0.1.0" }
```

```crux ignore
module main;
import vortex_common;

fn main(): i32 {
    if (vortex_common::value() == 42) {
        return 0;
    }
    return 1;
}
```

The block above is not run here because it needs the second package: the full example is
`examples/packages/` (`agni run --manifest-path examples/packages/vortex-packer/crux.toml --offline`).
`agni fetch` writes the lockfile (`agni.lock` or `crux.lock`) and `--locked` refuses to change it.

A dependency can also come from git, selected by commit hash, tag, branch, or SemVer requirement:

```toml
[dependencies]
rhift = { git = "https://example.com/rhift.git", rev = "0123456789abcdef0123456789abcdef01234567" }
weft = { git = "git@github.com:org/agni-packages.git", tag = "weft-v0.1.0", package = "weft" }
kit = { git = "https://example.com/kit.git", version = "^1.2" }
bleed = { git = "ssh://git@example.com/org/bleed.git", branch = "main", subdir = "packages/bleed" }
```

- **Ref selectors (mutually exclusive: exactly one required with `git`)**:
  - `rev`: a full 40- or 64-digit lower-case commit hash, or a short 7..63-digit lower-case hex
    prefix (ambiguous commit prefixes fail with an explicit ambiguous-prefix diagnostic rather than
    silently resolving a ref).
  - `tag`: an exact git tag name (`refs/tags/<tag>`; annotated tags are peeled to their target
    commit OID).
  - `branch`: a git branch name (`refs/heads/<branch>`).
  - `version`: a SemVer 2.0.0 requirement (`^`, `~`, `>=`, `<=`, `>`, `<`, `=`, exact `X.Y.Z`, `*`,
    comma-separated AND, and explicit pre-release comparators), picking the highest matching tag.
    With `package = "<pkg>"`, `<pkg>-vX.Y.Z` / `<pkg>-X.Y.Z` tags take priority when present; with
    `subdir = ".../<name>"`, `<name>-vX.Y.Z` / `<name>-X.Y.Z` tags match first and fall back cleanly
    to bare `vX.Y.Z` / `X.Y.Z` tags. If multiple packages in the graph depend on the same git
    target, compatible constraints resolve to a single shared commit and incompatible constraints
    fail with `PKG0001` naming both requirers.
- **Monorepo selectors (at most one optional)**:
  - `subdir`: a safe package-relative subdirectory inside the repository checkout (`/`-separated, no
    `..`, `\`, `:`, or symlink escapes).
  - `package`: locates the workspace member or nested package inside the repository whose
    `[package].name` matches (fails `PKG0001` if missing or ambiguous).

The manifest keeps your human selector (`tag`, `branch`, `version`, or short `rev`), while the
lockfile always pins the resolved full commit OID and the BLAKE3 checksum of its checkout tree (plus
`subdir` when nested). `agni fetch` (or the first plain build) checks the commit out into a shared
cache (`AGNI_HOME` / `CRUX_HOME`, else your user cache directory); subsequent plain builds (`build`,
`run`, `test`, `check`) reuse the locked commit and **never** silently re-resolve `branch`, `tag`,
`version`, or short `rev`.

- `--locked`: verifies against the pinned lock and refuses (`PKG0007`) if the lock is missing or
  stale, a cached checkout's checksum drifted, or (when online) a `tag` selector (or
  `version`-selected tag) moved upstream or vanished.
- `--offline`: resolves strictly from the warm cache and lockfile with zero network calls; a cold
  cache or uncached ref resolution is `PKG0002`.
- Security: accepts `https://`, `ssh://`, `file://`, and SCP-style `user@host:path` private SSH
  URLs (brackets, backslashes, leading `-` in host/user/path, and `..` traversal are rejected).
  Manifests loaded from non-`file://` remote git checkouts cannot declare `file://` git
  dependencies, `protocol.file.allow` is enabled only for direct `file://` URLs (`never` for
  remote URLs), `--` separates options from URLs, selector strings are strictly validated, and git
  runs without system/global config, hooks, filters, submodules, or terminal prompts (private SSH
  uses your configured SSH agent/keys).

```text
agni add <alias> --git <url> (--rev <hash> | --tag <tag> | --branch <branch> | --version <req>) [--subdir <dir> | --package <pkg>]
agni update [alias]
```

`agni add` updates `[dependencies]` in `agni.toml` cleanly while preserving comments and formatting
elsewhere in the file (rejecting `[dependencies.<alias>]` subtables or dotted keys with `PKG0001`),
then resolves and updates the lockfile (`--locked` still permits an identical no-op `add` and
refuses changes). `agni update [alias]` re-resolves `branch`, `tag`, `version`, and short `rev`
selectors from the remote (refusing `--offline` when remote lookup is needed), emits a clear warning
if a previously locked `tag` moved to a different commit SHA, and fails `PKG0007` if an unchanged
commit's cached checksum drifted.

Several packages in one repository share one lock through a workspace: the root `agni.toml` lists
them (it may also hold a `[package]` of its own).

```toml
[workspace]
members = ["engine", "tools/packer"]
```

`agni fetch` at the root writes one lockfile there for every member; `agni build` inside a member
uses that lock and builds only that member and what it depends on.

### Package Registry (`[registries]`)

Dependencies can also resolve from a sparse HTTP package registry (default `https://pkg.agnilang.org`, configurable under `[registries]` in `<config_dir>/config.toml` or `.agni/config.toml`; see `docs/architecture/package-registry.md`):

```toml
[registries]
default = "https://pkg.agnilang.org"

[dependencies]
foo = "^1.2"
internal_auth = { version = "~1.4.2", registry = "corp" }
```

- **Auth & publishing**: `agni login` stores a scoped bearer token (`agni logout` clears it); `agni publish` (`--dry-run` inspects the packed `.tar.gz` offline), `agni yank` (`--undo`), `agni owner` (`--add` / `--remove` / `--list`), and `agni add <alias> [<version_req>]` manage published releases and manifest entries.
- **Zero-trust lockfile (`format_version = 4`)**: `agni.lock` pins each registry dependency's exact SemVer version alongside both `archive_sha256` (compressed `.tar.gz` SHA-256) and `checksum` (unpacked BLAKE3 `tree_checksum`). Every archive is verified against both digests before cache activation (`PKG0007` on mismatch), and `--offline` / `--locked` enforce deterministic cache-only or pinned verification.

### Import restrictions

**Not yet (E0901)** A `pub import` cannot re-export an entire module.

```crux file=item.agni
module item;
pub fn value(): i32 { return 42; }
```

```crux file=main.agni expect-error=E0901
module app;
pub import item;
fn main() {}
```

**Not yet (E0003)** Glob imports cannot select every item in a module.
Name the items explicitly.

```crux file=item.agni
module item;
pub fn value(): i32 { return 42; }
```

```crux file=main.agni expect-error=E0003
module app;
import item::*;
fn main() {}
```

**Not yet (E0901)** Imports cannot form a cycle.

```crux file=a.agni
module a;
import b;
```

```crux file=b.agni
module b;
import a;
```

```crux file=main.agni expect-error=E0901
module app;
import a;
fn main() {}
```

`std::...` paths always resolve to the shipped standard library.
A local `std/` tree gives `E0116`. See the local `kit/` tree in `examples/imports/`.

## Counter-Intuitive Behavior & Watch-Outs

- **Paths are never resolved without an `import` (`E0110`)**: Even if `shapes/geometry.agni` sits right next to `main.agni`, writing `shapes::geometry::square(3)` without `import shapes::geometry;` fails with `E0110`. In Crux, `::` paths only follow names already bound by `import` (or the current module).
- **Private fields block `{ ... }` construction, not just field reads (`E0111`)**: Making a single field non-`pub` in a `pub struct` forbids external modules from constructing `Size { width: 3, id: 1 }`. Provide a `pub fn` constructor instead.
- **`pub(pkg)` cannot be re-exported via `pub import` (`E0111`)**: Even inside the same package, `pub import internal::helper;` fails with `E0111` if `helper` is `pub(pkg)`, because a `pub import` would expose it outside the package. Use a plain `import` or promote `helper` to `pub`.
- **Implementing a `pub` interface on a `pub` type requires `pub` conformance methods (`E0417`)**: Marking `pub struct S impl PubInterface` requires the required methods (`fn S.method`) to also be `pub`, or callers outside the module could not invoke the interface contract.
- **Standalone files cannot declare `module std;` (`E0116`)**: Even in a single-file script with no imports, claiming the `std` root is rejected so user code never masquerades as the standard library (`module app::std;` is fine).
- **Unused-import lint (`W0922`) counts comments, doc links, and inactive `@target` blocks**: Unlike strict AST-only unused-import checks, `--lint` treats an `import` as used if its local name appears in doc links (`{@link}`), comments, or disabled `@target` branches, as well as when a method call resolves through an imported `T impl I;` conformance.
- **Root-escape and alias collisions (`E0113`, `E0114`)**: Symlinks or relative paths that escape `--module-root` fail with `E0114`, and naming a `agni.toml` dependency the same as a local module folder fails with `E0113` instead of silently shadowing one with the other.

```crux expect-error=E0116
module std::tools;

fn main(): i32 {
    return 0;
}
```

```crux file=shapes/geometry.agni
module shapes::geometry;

pub struct Size {
    pub width: i32;
    id: i32;
}
```

```crux expect-error=E0111 file=main.agni
module modules::private_construct;

import shapes::geometry::Size;

fn main(): i32 {
    let s = Size { width: 3, id: 1 };
    return s.width;
}
```

Using a module path without an `import` fails with `E0110`:

```crux expect-error=E0110
module modules::unimported_path;

fn main(): i32 {
    return shapes::geometry::unit;
}
```

