# Writing first-party Agni

The standard library and the packages are examples people copy. Aim for a reader who knows the language and has never seen this module. Give them a name for each domain decision, put the ordinary path in reading order, and make costs and failure boundaries visible.

## Names and types

| Item | Convention |
|---|---|
| Types, traits and interfaces | `PascalCase` |
| Modules, files, functions, methods, parameters, locals, fields and enum variants | `snake_case` |
| Constants | `SCREAMING_SNAKE_CASE` |
| Predicates | Choose a question such as `is_empty`, `has_capacity`, `can_retry` or `should_flush` |
| Measures | Use a domain type or an explicit unit such as `timeout_ms` or `size_bytes` |
| Abbreviations | Keep familiar protocol names. Expand local shorthand where the role is unclear. |

Use the spelling of the external declaration for raw ABI bindings. An integer-backed enum gives a closed set of choices names and stable values. Independent bits need typed flags. A count, limit, mask or version can be a constant. Keep an open set of external codes representable. Validate raw input before constructing a closed enum. Keep a distinct type for each handle domain.

Read an API at the call site. Two adjacent literal booleans often hide a mode and a lifetime. Use a named operation, an enum for each independent choice or a small options value. For example, a statement cache decision can say `stmt_cache_allowed(.transaction, .explicit_tx)`. When two independently measured predicates are available, preserve all meaningful combinations. Do not collapse two states just because one example produces the same result.

## API families

Start with the smallest useful operation. Provide explicit control of allocation, scheduling, capacity and resource lifetime at the point a caller needs it. A convenience operation delegates to the same implementation and has a documented cost. Avoid obligatory builders, type erasure and heap allocation for simple values.

* Prefer `new`, `with_capacity` and the corresponding `try_` forms when there is an infallible alternative. Put the allocator last in an explicit `_in` form. Preserve allocation failure behavior and growth guarantees.
* Use `len`, `is_empty`, `contains`, `get`, `clear` and `reserve` consistently. Distinguish additional space from total capacity.
* Use `as_` for a borrowed view, `into_` for a consuming conversion, and `clone` for explicit independent ownership. Name any work that may block or copy. Keep the order of common arguments and the meanings of results consistent across synchronous and asynchronous entry points.
* Choose an integer width that fits the domain. Check incoming lengths before allocation and native calls. A guard using a literal or a named integer constant can prove a conversion safe, including on the right side of a short-circuit expression. Immutable loop indices inherit fixed range bounds. Use saturation only when the API calls for clamping. Explain where a representation intentionally loses precision.
* Use `ArrayList.from_slice` or `try_from_slice` to take an independent copy of contiguous values. Reserve once before appending a known batch. Keep separate storage for independently mutable rows.
* Prefer private visibility until a consumer needs the symbol. Before changing a public name or type, find its consumers, document the migration, and test layout, numeric values, unknown wire values and inferred contracts. Record breaking changes in release notes. Avoid compatibility aliases.

## Control flow and ownership

Prefer `let`. Use `var` when the binding, a field, an element or a borrowed place must change. Keep the narrowest practical scope. A binding that names a domain decision, bounds a loan, controls a drop or makes a debugger useful earns its place.

```agni
module main;

import std::slice;

/// Borrow the input and return its first value, or zero for an empty slice.
pub fn first_or_zero(values: Slice<i32>): i32 {
    if (values.is_empty()) {
        return 0;
    }
    return values[0];
}
```

Reject invalid inputs before the ordinary path. Use `try` for unchanged propagation and explicit matches for translation, recovery, telemetry or cleanup. Prefer direct predicates and element iteration. Keep indices where offsets, partial progress or mutation are part of the algorithm. Use exhaustive matches for state machines. Leave a nested guard in place when extracting it would move a lock boundary, change allocation inference or obscure a transaction.

Avoid unnecessary intermediate collections, clones and repeated allocation. Reserve once for a known useful size. Preserve the ordering of allocation, validation, cancellation, callbacks and cleanup. Keep unsafe regions small. A safety comment names the invariant, who establishes it and how long it holds. Use the compiler's `/// SAFETY(class): justification` form. Explain why an ignored failure is safe at that site. A restatement of the operation adds no evidence.

## Documentation and organization

Write `///` at the owning public declaration. State the result and boundaries a caller needs. Include relevant borrowing, lifetime, mutation, allocation, failure, panic, complexity, concurrency, cancellation and platform behavior. Include a checked example for a non-obvious workflow. Keep internal milestone numbers out of public prose. A facade should link to the owner rather than duplicating its contract.

Group imports, public domain types and constants, constructors, operations and conversions before private implementation and tests when dependencies permit. Split a file along responsibilities. Review functions over 60 lines, more than five inputs, nesting deeper than three, complexity over 15 or files over 800 lines. A threshold starts a review. Retain straightforward tables and explicit protocol state machines when splitting would hide invariants. Compare substantial duplicate bodies and sync/async pairs before extracting helpers.

## Review and verification

1. Start from a named revision. Inventory every owned source, including tests. Verify generated paths against the generator inventory.
2. Inspect the effective policy with `agni lint --policy --json`. Review fixes before applying them and check that a second pass is stable. A first-party build must leave source unchanged.
3. Run the package and standard-library checks. Exercise failures as well as success. Include active platform branches, consumer examples, diagnostics and documentation.
4. Compare the public surface, allocation contracts, output bytes, deterministic work and emitted code. Measure throughput and latency separately under controlled conditions. Report unmeasured costs explicitly.

Compiler implementation code follows the repository's C++ formatting, clang-tidy and diagnostic registry checks. Keep checked-language analyses in the compiler. Keep comparisons across files and large inventories outside the interactive build path.

## HTTP writer migration

Pass a `std::http::core::h1::HeadOptions` value after the headers in `encode_request_head` and `encode_response_head`. Name `content_len`, `chunked` and `keep_alive` at the call site. The defaults are no declared length, no chunk framing and no connection reuse. Preserve the distinction between `null` and an explicit zero length.

Pass `std::http::message::ResponseWriteOptions { keep_alive: reuse, is_head: head }` after the writer in `Response.write_to`. Both fields default to `false`. The HEAD path must leave the body untouched.

## Reproducing the inventory

Run these commands from the compiler checkout. Stage new source paths so the Git inventory can see them.

```sh
python3 -IB scripts/audit_first_party.py --scope stdlib --enforce --limits scripts/first_party_limits.json --json /tmp/quality-stdlib.json
python3 -IB scripts/audit_first_party.py --root ../agni-packages --scope packages --enforce --limits ../agni-packages/scripts/first_party_limits.json --json /tmp/quality-packages.json
```

Both commands reject every missing public declaration comment, missing safety justification and unexplained empty error arm found by the source scanner. Omit `--enforce` for an inventory. Use `--revision` to inspect a committed tree or `--base` to compare findings by file, declaration, rule and occurrence count.

## Regression checks

The standard library policy test checks every source as a root. Any diagnostic, including an informational suggestion, fails that check. Run it on each target because platform imports change which declarations are reachable.

Each repository records its own structural limits in `scripts/first_party_limits.json`. CI checks the count of findings per rule and the sum and maximum of reported sizes for quantitative rules. A previously absent category starts at zero. Keep the complete report when reviewing a change. An unchanged count can conceal a new problem in one file and a fix in another. Reduce the limits after removing debt. Document any justified increase in the same change.

## Ownership and API changes

SQL clients import `std::sql::ColumnKind`. Implement `ColReader.col_type` with this return type and replace raw `COL_*` constants with named cases. For example, `ColumnKind.integer` is 1 and `ColumnKind.null_value` is 5. Serialize with `.raw()` and handle a missing value when `ColumnKind.from_raw(tag)` encounters an unknown tag.

Handle `ServerEventKind.read_error` when matching server events exhaustively. A failed read and a clean shutdown have different operational meanings. Keep `Exchange.read_body` borrowed for immediate access. Asynchronous reads need storage that survives suspension. The same distinction applies to pool acquisition. The asynchronous operation must preserve queue position, handle cancellation and wake waiters after releasing the lock. Share decisions and byte handling across paths while keeping each lifetime explicit.

The source scanner covers top-level declarations and recognizes adjacent documentation and safety tags. It cannot establish that a reason is sufficient or that an API is reachable. The compiler checks typed error payloads, casts and private references in the active graph. Review the two reports together. The complexity estimate weights decisions by brace depth and counts short-circuit operators. The duplicate report compares substantial bodies while retaining literal values. A shared body with different ownership or scheduling obligations needs a separate review.
