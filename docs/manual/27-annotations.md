# User annotations and `const for`

Agni lets libraries and applications attach typed compile-time metadata (`@module::Type`) to declarations, fields, variants, and functions, and unroll checked loops over fields or enum variants with `const for` and `std::meta`. Unlike token macros, every annotation struct and `const for` body is type-checked and borrow-checked once under ordinary module visibility rules.

## Mental Model

Think of Agni's reflection and metadata system as **two zero-overhead compile-time layers** plus **one opt-in runtime layer**:

1. **Typed annotations (`@meta::annotation`)**: An annotation is a plain `Copy` struct holding compile-time constants (`u8`, `bool`, `StringView`, nested constant structs). You attach it with `@module::Type { ... }` (or `@module::Type` for defaults) to `"struct"`, `"enum"`, `"field"`, `"variant"`, or `"fn"` targets.
2. **Compile-time unrolling (`const for` + `std::meta`)**: A `const for` loop over `meta::fields<T>()`, `meta::variants<E>()`, `v.fields()`, or `meta::methods<T>()` is **not** a runtime loop. At monomorphization time, the compiler expands one copy of the loop body per field, variant, or method, binding `f` / `v` / `m` to a compile-time handle (`meta::Field`, `meta::Variant`, `meta::Method`). Constant conditions (`if (f.has<Skip>())`, `if (f.is<u32>())`) fold away untaken branches completely, leaving straight-line code and **zero** runtime metadata tables.
3. **Opt-in runtime descriptors (`reflect` + `std::reflect`)**: When an application genuinely needs runtime field iteration or annotation lookup (e.g., an editor inspector or dynamic config binder), marking `reflect struct` / `reflect enum` emits a static read-only descriptor table—and only for types actually queried via `std::reflect`.

## Why This Design

- **Typed `const for` vs Rust procedural macros (`#[derive(...)]`)**: Rust procedural macros run as separate crates over untyped `TokenStream`s: IDE type-checking stops at macro boundaries, hygiene bugs are subtle, and type errors appear only after macro expansion. In Agni, `const for <F: Bound>(f in meta::fields<T>())` type-checks and borrow-checks the loop body **once** against the bound `F`, operates under normal module privacy, and reports precise field-level diagnostics (`E0806`) at the call site.
- **Zero-cost compile-time default vs always-on runtime reflection**: Languages like C# or Go embed reflection metadata for types in the binary. Agni keeps `std::meta` purely compile-time so unused metadata costs zero bytes, and gates runtime tables behind `reflect`.
- **Encapsulation by default (`@meta::fields("all")`)**: External `meta::fields<T>()` skips non-`pub` fields unless `T` opts in with `@meta::fields("all")` (while `meta::has_hidden<T>()` lets generic code detect hidden fields and `static_assert`). A library never accidentally leaks private invariants to external serialization code.
- **Why `@meta::annotation` requires `Copy` + const-representable fields (`E0807`)**: Annotation payloads must fold into compile-time constants and read-only `.rodata` descriptors without destructors, heap allocations, or mutable state.

## Coming from C / C++ / Rust

| Feature | C / C++ | Rust | Agni |
|---|---|---|---|
| Metadata on declarations | C++ `[[attr]]` (fixed set, untyped) | `#[attr]` / derive helper attributes (tokens) | `@meta::annotation("...")` typed `Copy` structs |
| Compile-time field iteration | Template tuple tricks / C++26 `std::meta` | `#[derive(...)]` proc-macros (separate crate) | `const for <F: Bound>(f in meta::fields<T>())` |
| Type-checking generic derivations | Instantiation-time only (template SFINAE / concepts) | Checked only after proc-macro expansion | Body checked once against `<F: Bound>` (`E0806` per field) |
| Private field protection | Macros/reflection vary | Proc-macros see private fields in same crate | External `meta::fields` skips non-`pub` unless `@meta::fields("all")` |
| Runtime inspection | C++ RTTI (`typeid`, no fields) | `std::any::Any` (no fields) | Opt-in `reflect struct` + `std::reflect` |

## Declaring and attaching annotations

Declare an annotation by placing `@meta::annotation(...)` on any non-generic `Copy` struct (including a `ref struct` holding `StringView` literals). List the permitted attachment targets from `"struct"`, `"enum"`, `"field"`, `"variant"`, and `"fn"`.

```agni file=net.agni
module net;

import std::string::StringView;

@meta::annotation("field")
pub struct Bits impl Copy {
    pub bits: u8;
}

@meta::annotation("field")
pub struct Skip impl Copy {}

@meta::annotation("struct", "enum", "variant", "fn")
pub ref struct Tag impl Copy {
    pub label: StringView = "default";
}
```

```agni file=main.agni run expect-exit=0
module manual::ua_basics;

import net;
import std::meta;

@net::Tag { label: "player" }
pub struct Player {
    @net::Bits { bits: 5 }
    pub team: u32;
    @net::Skip
    pub cached_id: u32;
}

@net::Tag
pub enum Packet {
    @net::Tag { label: "ping" }
    Ping { pub seq: u16 },
    Pong,
}

fn main(): i32 {
    var annotated_fields: usize = 0;
    const for (f in meta::fields<Player>()) {
        if (f.has<net::Bits>()) {
            annotated_fields += 1;
        }
        if (f.has<net::Skip>()) {
            annotated_fields += 1;
        }
    }
    var variants: usize = 0;
    const for (v in meta::variants<Packet>()) {
        discard v.tag();
        variants += 1;
    }
    if (annotated_fields != 2 || variants != 2) {
        return 1;
    }
    return 0;
}
```

- Every user annotation use is module-qualified (`@module::Name`). Bare `@module::Name` uses the struct's field defaults (`E0801` if a required field has no default or target does not match; `E0803` if repeated on the same item).
- Initializers evaluate at compile time under the constant evaluation budget (`E0802` for non-constant values or type mismatches).
- Invalid `@meta::annotation` declarations (non-`Copy` types, non-const-representable fields, `c union`, `distinct`) report `E0807`.

## Compile-time iteration and derivation

A `const for` loop iterates `meta::fields<T>()` (requiring `T: meta::Record`, implemented by every `struct` and `c struct`), `meta::variants<E>()` (`E: meta::Enum`), or `v.fields()` over a variant's payload fields. Putting bounds on `<F: Bound>` type-checks the loop body once against `F`, then specializes each copy per field at instantiation:

```agni run expect-exit=0
module manual::ua_derive;

import std::meta;

pub interface Checksum {
    fn checksum(self: &Self): u32 {
        var acc: u32 = 0;
        const for <F: Checksum>(f in meta::fields<Self>()) {
            acc = acc +% f.get(self).checksum();
        }
        return acc;
    }
}

u32 impl Checksum;
pub fn u32.checksum(self: &Self): u32 {
    return *self;
}

pub struct Header impl Checksum {
    pub magic: u32;
    pub flags: u32;
}

pub struct Custom impl Checksum {
    pub raw: u32;
}
pub fn Custom.checksum(self: &Self): u32 {
    return self.raw + 100;
}

fn main(): i32 {
    let h = Header { magic: 10, flags: 5 };
    let c = Custom { raw: 7 };
    if (h.checksum() != 15 || c.checksum() != 107) {
        return 1;
    }
    return 0;
}
```

- Hand-written interface implementations (`Custom`) override interface default bodies automatically.
- Constant conditions (`if (f.has<Skip>())`, `if let b = f.annotation<Bits>()`, `f.is<T>()`) fold away untaken branches at every optimization level, emitting straight-line code with zero reflection tables when runtime `reflect` is unused.

## `const fn`, visibility, and runtime `reflect`

`const for` also runs inside `const fn` at compile time (used for arrays, lookup tables, and `static_assert`). External `meta::fields<T>()` skips non-`pub` fields by default (`meta::has_hidden<T>()` reports true) unless `T` explicitly opts in with `@meta::fields("all")`. Types marked `reflect` emit read-only runtime descriptor tables queried through `std::reflect`:

```agni file=model.agni
module model;

import std::string::StringView;

@meta::annotation("struct", "field", "variant", "fn")
pub ref struct Label impl Copy {
    pub text: StringView;
}

@meta::fields("all")
pub struct SecretPair {
    pub shown: u32;
    hidden: u32;
}

pub fn make_pair(a: u32, b: u32): SecretPair {
    return SecretPair { shown: a, hidden: b };
}

@model::Label { text: "Audio" }
pub reflect struct Audio {
    @model::Label { text: "Volume" }
    pub volume: f32;
}
```

```agni file=main.agni run expect-exit=0
module manual::ua_const_and_reflect;

import model;
import std::meta;
import std::reflect;
import std::string::StringView;

const fn u32_field_count<T: meta::Record>(): usize {
    var count: usize = 0;
    const for <F>(f in meta::fields<T>()) {
        if (f.is<u32>()) {
            count += 1;
        }
    }
    return count;
}

fn same_sv(a: StringView, b: StringView): bool {
    if (a.byte_len() != b.byte_len()) {
        return false;
    }
    var i: usize = 0;
    while (i < a.byte_len()) {
        if (a.bytes()[i] != b.bytes()[i]) {
            return false;
        }
        i += 1;
    }
    return true;
}

fn main(): i32 {
    if (meta::has_hidden<model::SecretPair>()) {
        return 1;
    }
    let pair = model::make_pair(10, 32);
    if (pair.shown != 10) {
        return 2;
    }
    if (u32_field_count<model::SecretPair>() != 2) {
        return 2;
    }
    let info = reflect::info<model::Audio>();
    if let top = info.annotation<model::Label>() {
        if (!same_sv(top.text, "Audio")) {
            return 3;
        }
    } else {
        return 4;
    }
    var fields = reflect::fields<model::Audio>();
    if let f = fields.next() {
        if let lbl = f.annotation<model::Label>() {
            if (!same_sv(lbl.text, "Volume")) {
                return 5;
            }
        } else {
            return 6;
        }
    } else {
        return 7;
    }
    return 0;
}
```

- `meta::of<T>().annotation<A>()` and `meta::annotation<A>(path::f)` inspect struct/enum and function annotations directly at compile time.
- Inside `const for`, `f.has_default(): bool` checks whether a struct field declares a default value (`true` only on structs with a default; `false` on variant fields), and `f.default(): F` materializes that constant default value at compile time (failing compilation if `has_default()` is `false`).

```agni run expect-exit=0
module manual::ua_field_defaults;

import std::meta;

pub interface ToU32 {
    fn to_u32(self: &Self): u32;
}
u8 impl ToU32;
pub fn u8.to_u32(self: &Self): u32 { return *self as u32; }
u16 impl ToU32;
pub fn u16.to_u32(self: &Self): u32 { return *self as u32; }
bool impl ToU32;
pub fn bool.to_u32(self: &Self): u32 { return if *self { 1 } else { 0 }; }

pub struct ServerCfg impl Copy {
    pub retries: u8 = 3;
    pub port: u16 = 8080;
    pub tls: bool;
}

const fn count_defaults<T: meta::Record>(): usize {
    var total: usize = 0;
    const for (f in meta::fields<T>()) {
        if (f.has_default()) {
            total += 1;
        }
    }
    return total;
}

fn default_u32_sum<T: meta::Record>(): u32 {
    var sum: u32 = 0;
    const for <F: ToU32>(f in meta::fields<T>()) {
        if (f.has_default()) {
            let v: F = f.default();
            sum += v.to_u32();
        }
    }
    return sum;
}

fn main(): i32 {
    static_assert(count_defaults<ServerCfg>() == 2, "expected 2 defaults");
    if (default_u32_sum<ServerCfg>() != 8083) {
        return 1;
    }
    return 0;
}
```

## Deprecation (`@deprecated`)

Mark functions, methods (`fn T.m`), structs, enums, enum variants, interfaces, type aliases, constants, statics, and struct fields as deprecated with `@deprecated` (canonical) or `@lint::deprecated`. The compiler and language server emit warning `W0937` at every use site (and attach LSP `Deprecated` strikethrough tags in editors).

Three argument forms are supported:

- `@deprecated` — bare marker (`'name' is deprecated`)
- `@deprecated("reason")` — positional replacement message (`'name' is deprecated: reason`)
- `@deprecated(since = "0.5.0", note = "use new_fn")` — named `since` and/or `note` metadata (`'name' is deprecated (since 0.5.0): use new_fn`)

References inside a deprecated declaration's own body or signature do not emit `W0937`, and individual use sites can opt out with `// agni:allow(W0937)`:

```agni run expect-exit=0
module manual::deprecation_forms;

@deprecated("use new_add instead")
fn old_add(a: i32, b: i32): i32 {
    return a + b;
}

@deprecated(since = "0.5.0", note = "use ConfigV2")
pub struct OldConfig {
    @deprecated(note = "use timeout_ms")
    pub timeout: i32;
    pub timeout_ms: i32;
}

@deprecated
const LEGACY_LIMIT: i32 = 16;

fn main(): i32 {
    // agni:allow(W0937)
    let cfg = OldConfig { timeout: 1, timeout_ms: 1000 };
    // agni:allow(W0937)
    let sum = old_add(cfg.timeout_ms, LEGACY_LIMIT);
    if (sum != 1016) {
        return 1;
    }
    return 0;
}
```

```agni compile
module manual::deprecation_allow;

@deprecated(since = "0.5.0", note = "use v2")
fn v1(): i32 {
    return v1(); // self-recursion does not warn
}

fn caller(): i32 {
    // agni:allow(W0937)
    return v1();
}

fn main() {}
```

## Common diagnostics

Compiler annotations have their own rules. For example, the built-in
[`@target` conditions](12-targets.md) can select a function for a target.

```agni compile
module manual::target_annotation;

@target::pointer_width("64")
fn wide() {}

fn main() {}
```

The proposed `@codegen::naked` annotation in section 15 of the specification
is still unavailable. The compiler reports `E0801` for the unknown annotation.

```agni expect-error=E0801
module manual::naked_annotation;

@codegen::naked
fn bare() {}

fn main() {}
```

Mismatched annotation targets or unqualified uses fail with `E0801`.
Invalid annotation struct declarations fail with `E0807`.

```agni expect-error=E0801
module manual::ua_bad_target;

@meta::annotation("struct")
pub struct OnlyStruct impl Copy {}

struct Holder {
    @manual::ua_bad_target::OnlyStruct
    pub x: i32;
}

fn main(): i32 {
    return 0;
}
```

```agni expect-error=E0807
module manual::ua_bad_decl;

@meta::annotation("field")
pub struct NotAllowed {
    pub cb: fn(): i32;
}

fn main(): i32 {
    return 0;
}
```

Calling `meta::fields<T>()` outside `const for` (or returning a field handle from `const for`) reports `E0805`, and a field missing a `<F: Bound>` requirement reports `E0806`:

```agni expect-error=E0805
module manual::ua_bad_meta;

import std::meta;

struct S {
    pub x: i32;
}

fn main(): i32 {
    discard meta::fields<S>();
    return 0;
}
```

```agni expect-error=E0806
module manual::ua_bad_bound;

import std::meta;

interface Marker {}
struct Missing { pub x: i32; }
struct Boxed { pub m: Missing; }

fn check_all<T: meta::Record>() {
    const for <F: Marker>(f in meta::fields<T>()) {
        discard f.name();
    }
}

fn main(): i32 {
    check_all<Boxed>();
    return 0;
}
```

See `docs/Agni_Language_Spec.md` §13 and [chapter 13](13-diagnostics.md) for exact grammar, constant-representation, diagnostic codes, and caching rules.

## Counter-Intuitive Behavior & Watch-Outs

- **`const for <F: Bound>` checks every field's type *before* checking `if` conditions inside the body (`E0806`)**: Wrapping `f.get(x).checksum()` inside `if (!f.has<Skip>())` still requires every field of `T` to satisfy `Bound` because `<F: Bound>` is verified per field on the loop header itself. When only a subset of fields conform or match a specific type, iterate without a header bound (`const for (f in meta::fields<T>())`) and narrow with `f.is<U>()`, `f.get_if<U>(self)`, or an annotation check.
- **Every user annotation attachment must be module-qualified (`E0801`)**: Even inside the module that defines `Tag`, attaching `@Tag` without its module prefix fails with `E0801`; write `@my_mod::Tag`.
- **Annotation arguments must evaluate at compile time (`E0802`) and cannot repeat on one item (`E0803`)**: Calling a non-`const` function inside `@m::Tag { ... }` triggers `E0802`, and attaching `@m::Tag` twice on the same struct, field, variant, or function triggers `E0803`.
- **`meta::Field` / `meta::Variant` / `meta::Method` handles cannot escape `const for` (`E0805`)**: You cannot store `f` in an array, return it, or pass it to another function, and `meta::annotation<A>(f)` requires a direct function path rather than a runtime function pointer variable (`E0805`).
- **Generic `const for` loops over arbitrary structs often need `<linear ref F: Bound>`**: Without `ref`, a field holding a borrowed type (`StringView`, `&T`) fails the bound check; adding `ref` (and `linear` where appropriate, as `std::ops::Eq` and `std::hash::Hash` do) admits structs containing borrowed fields.

Wrapping a non-conforming field in `if (!f.has<Skip>())` inside a `<F: Bound>` header still fails with `E0806`, and repeating a user annotation or using a non-constant initializer fails with `E0803` / `E0802`:

```agni expect-error=E0806
module manual::ua_header_bound_all_fields;

import std::meta;

@meta::annotation("field")
pub struct Skip impl Copy {}

interface Mark { fn mark(self: &Self): i32; }
u32 impl Mark;
pub fn u32.mark(self: &Self): i32 { return 1; }

struct Plain { v: i32; }
struct Row {
    pub a: u32;
    @manual::ua_header_bound_all_fields::Skip
    pub b: Plain;
}

fn sum<T: meta::Record>(x: &T): i32 {
    var acc = 0;
    const for <F: Mark>(f in meta::fields<T>()) {
        if (!f.has<manual::ua_header_bound_all_fields::Skip>()) {
            acc += f.get(x).mark();
        }
    }
    return acc;
}

fn main(): i32 {
    let r = Row { a: 1, b: Plain { v: 2 } };
    return sum(&r);
}
```

```agni expect-error=E0803
module manual::ua_repeated;

@meta::annotation("field")
pub struct Tag impl Copy { pub n: i32 = 1; }

struct S {
    @manual::ua_repeated::Tag { n: 1 }
    @manual::ua_repeated::Tag { n: 2 }
    pub x: i32;
}

fn main() {}
```

```agni expect-error=E0802
module manual::ua_nonconst;

@meta::annotation("field")
pub struct Tag impl Copy { pub n: i32; }

fn runtime_num(): i32 { return 7; }

struct S {
    @manual::ua_nonconst::Tag { n: runtime_num() }
    pub x: i32;
}

fn main() {}
```
