# OO syntax (`language = "2026"`, default) and migrating from legacy

Agni's `language = "2026"` mode is now the **default** language mode. It streamlines method
declarations, type-level access, conformances, and call-site ergonomics while keeping the same
value-type semantics, ownership model, and runtime layout. Packages that have not migrated yet may
opt back into legacy mode explicitly with `language = "legacy"` in `agni.toml` or `--language=legacy`
on the CLI.

## Language mode selection

`language = "2026"` is selected by default when omitted. You may still record it explicitly under
`[package]` in `agni.toml`:

```toml
[package]
language = "2026"
name = "my_app"
version = "0.1.0"
```

To keep an unmigrated package in legacy mode temporarily:

```toml
[package]
language = "legacy"
name = "my_legacy_app"
version = "0.1.0"
```

You can scaffold a new package (defaulting to `2026`) with:

```sh
agni new my_app
```

For one-off commands against a legacy package or standalone file, pass `--language=legacy` to
`agni check`, `agni run`, `agni test`, `agni fmt`, or `agni doc`.

## Running the migration tool

Preview mechanical rewrites before writing any files:

```sh
agni fix --migrate=oo-syntax --dry-run
```

Apply the rewrites across the package:

```sh
agni fix --migrate=oo-syntax --apply
```

What `agni fix --migrate=oo-syntax` covers:

- **Whole-package coverage.** Migrates every unit loaded from the package entry plus remaining `.agni`
  files discovered under the package source root(s) (such as unimported sibling modules and alternate
  target or test files). Root-level `build`, `target`, `vendor`, `third_party`, `node_modules`, hidden
  directories, and excluded dependency roots are skipped.
- **Inactive `@target` / `@build::feature` branches.** Parses and migrates source files across
  target/feature variants so inactive conditional branches are not left in legacy syntax.
- **Safety and verification.** Checks original file SHA-256 digests before applying edits to reject
  stale diffs. On `--apply`, the tool runs post-apply verification checks under `--language=2026` for
  the entry package and extra discovered targets.
- **Preserved exceptions.** Constructs that intentionally keep explicit syntax are reported as
  preserved exceptions pointing to this guide rather than rewritten.

## Rewrite summary

| Area | Legacy syntax | `language = "2026"` |
|---|---|---|
| Shared receiver | `fn T.m(self: &Self, x: i32)` | `fn T.m(x: i32)` |
| Mutable receiver | `fn T.m(self: &mut Self, x: i32)` | `mut fn T.m(x: i32)` |
| By-value receiver | `fn T.m(self: Self)` | `move fn T.m()` |
| Associated / static declaration | `fn Type.make(...)` | `fn Type::make(...)` |
| Type-level call | `Type.create(100)`, `T.make(1)` | `Type::create(100)`, `T::make(1)` |
| Qualified interface member | `fn Vec3.Mul<i32>.mul(...)` | `fn Vec3::Mul<i32>.mul(...)` |
| Enum variant access | `Event.resize { ... }` | `Event::resize { ... }` |
| Direct struct conformance | `struct S impl I { ... }` | `struct S: I { ... }` |
| Direct enum conformance | `enum E impl I { ... }` | `enum E: I { ... }` |
| Backed native enum | `enum Code: u16 impl I { ... }` | `enum Code: u16 impl I { ... }` |
| C enum conformance | `c enum C: u32 impl I { ... }` | `c enum C: u32 impl I { ... }` |
| Interface composition | *(new)* | `interface Living: Damageable, Healable` |
| Field delegation | *(new)* | `struct Player: Living(health)` |
| Struct field shorthand | `Point { x: x, y: y }` | `Point { x, y }` |
| Contextual factory call | `let p: Point = Point.create(100);` | `let p: Point = .create(100);` |
| Shorthand closures | `fn(x: Item): bool => x.active` | `x => x.active`, `(a, b) => a.key < b.key`, `() => refresh()`, `x => { process(x); }` |

Instance method declarations, field reads, and method calls continue to use `.` (`fn Point.sum()`, `point.x`, `point.sum()`).

## Preserved exceptions

These forms remain explicit in `language = "2026"` and are intentionally left untouched by the
migration tool:

- **`pin self` receivers.** Pinned methods keep their explicit `pin self` parameter.
- **Destructors.** `drop fn T(self: &mut T) { ... }` keeps its explicit `self` signature.
- **Field-scoped views.** Receivers that narrow borrowed fields (`self: &mut World.{entities, clock}`)
  keep their explicit `self` annotation.
- **Conditional and standalone `impl` statements.** `Box<T: Eq> impl Eq;` and `u32 impl Hash;` keep
  `impl`.
- **Backed native enums and C enums.** Because `:` specifies the integer representation, conformances
  keep `impl` (`enum Code: u16 impl I`, `c enum Color: u32 impl I`).

## Parameter defaults policy

Functions and inherent methods in `language = "2026"` may declare trailing constant default values:

```agni ignore
fn Point::create(x: i32, y: i32 = 0): Point {
    return Point { x, y };
}
```

Rules:

- Defaults must be trailing parameters with constant expressions.
- Defaults apply to **direct calls only**.
- Defaults are forbidden on interface requirements and on concrete implementations of interface
  requirements.
- There are **no named arguments**; omitted parameters are filled strictly from the right.

## Formatting and verification workflow

After applying the migration and updating `language = "2026"` in `agni.toml`:

```sh
agni fmt --language=2026
agni check --language=2026
agni test --language=2026
agni doc --language=2026
```

Once `language = "2026"` is active (the default, or saved explicitly under `[package]` in
`agni.toml`), `--language=2026` is optional for package commands.

## Related docs

- [Structs and methods](../manual/04-structs-methods.md#language-mode-2026)
- [Optionals, enums and `match`](../manual/08-optionals-enums.md#language-mode-2026)
- [Agni for agents](../agents/agni-for-agents.md#language-mode-2026)
