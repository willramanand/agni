# LC5 Sealed Contract Shapes (Part 1 & Part 2 Handoff)

> Status — accepted. Reviewed at `c7f90da6b`.

## 1. Overview

LC5 replaces compiler name-keyed checks against `std.memory.arena`, `std.dylib`, `std.thread`, and `std.jobs` (roadmap row `LC5`, [structural-capabilities.md](structural-capabilities.md#6-sealed-contract-shapes-lc5)) with sealed std contract shapes (`@runtime::lang_item(...)`) and structural capability rules (`Unique<T>`, `NoDrop`, `Owned`).

## 2. Landed in LC5 Part 1

1. **`src/lang_items.hpp`**
   - Added `LangItem::Unique` (`std.memory.core.Unique`, `Struct`, arity 1), bound via `@runtime::lang_item("Unique")`.
   - Added `ContractRole` / `contract_items` descriptor table (`region`, `region_create`, `region_try_create`, `stable_list`, `stable_list_push`, `stable_list_get`, `scope_entry`, `scoped_spawn`, `foreign_symbol`, `foreign_table`) for Part 2 binding without triggering `checker.cpp:1221` (`unknown function lang item`) prematurely.
2. **`src/builtin_roles.hpp`**
   - Added `CapabilityContract` / `capability_contracts` registry enumerating structural bounds (`Copy`, `Plain`, `Zeroable`, `Transfer`, `Share`, `ReloadSafe`, `Owned`, `NoDrop`).
3. **`stdlib/std/memory/core.agni` & `stdlib/std/memory.agni`**
   - Defined `@runtime::lang_item("Unique") pub struct Unique<linear T>` (`!Copy` via `Unique<T> impl not Copy;`, conditional `impl unsafe Share / Transfer / ReloadSafe`), `new_unchecked`, `dangling`, `as_ptr`, `as_mut_ptr`, `into_raw`.
   - Defined `pub unsafe interface Region { unsafe fn alloc_raw(self: &Self, layout: Layout): u8* fails AllocError; }` (uses `Layout` because `checker.cpp:30457` refuses generic methods on interfaces).
   - Defined `pub unsafe interface StableList {}`.
4. **Stdlib Migrations**
   - `stdlib/std/memory/arena.agni`: `Arena impl unsafe Region` (`Arena.alloc_raw`) and `ArenaList<ref T> impl Copy, unsafe StableList`.
   - `stdlib/std/collection/small_list.agni`: migrated `SmallList<linear T, const N>.heap_ptr` to `Unique<T>` and removed its 3 manual `impl unsafe Share / Transfer / ReloadSafe` opt-ins.
   - `stdlib/std/collection/array_list.agni`: migrated `ArrayListIntoIter<T>.ptr` and `FrozenList<T>.ptr` to `Unique<T>` and removed all 5 of their manual `impl unsafe` opt-ins.
   - Deferred to LC5 Part 2 / LC4: `ArrayList<linear T>.ptr: T*` (`runtime/debug/{crux.natvis,crux_gdb.py,crux_lldb.py}` inspect `ArrayList.ptr` directly as a raw `T*`), plus remaining `Deque`/`Map`/`Set`/`OrderedMap`/`Store` migrations alongside `ArrayList`.

## 3. Exact `src/checker.cpp` Tables to Delete in LC5 Part 2

Roadmap original line references correspond to the current `src/checker.cpp` sites below:

| Roadmap Ref | Current `src/checker.cpp` Lines | Name-Keyed Condition / Logic | LC5 Part 2 Replacement |
|---|---|---|---|
| `11723-11731` | `13891-13897` | `f.fresh_loan && (argument.needs_cleanup() \|\| (!argument.copyable() && type_mentions_parameter(argument)))` | Replace special case with `T: NoDrop` bound in `resolve_bounds` (`31855`) / `check_bounds` (`5699`) evaluating `!needs_cleanup()`. |
| `26923-26951` | `31040-31044` | `sealed_carrier`: `unit->shipped_std && unit->module.name == "std.memory.arena"` checking `Arena.create`, `Arena.try_create`, `ArenaList.get` | Key `sealed_carrier` off `ContractRole::FreshLoan` / `ContractRole::CarriedView`. |
| `26670-26675` | `31315-31320` | `threads = unit->module.name == "std.thread"`, `jobs = unit->module.name == "std.jobs"`, `Scope.start` / `scope` / `Pool.scope` | Bind `f.scoped_spawn` & `f.scope_entry` via `ContractRole::ScopedSpawn` / `ContractRole::ScopeEntry` on `@runtime::lang_item(...)`. |
| `26923-26951` | `31326-31336` | `unit->shipped_std && unit->module.name == "std.memory.arena" && f.name == "ArenaList.push"` (`whole = true, opaque = true`) | Bind via `ContractRole::StableStore` on `StableList` / `ArenaList.push`. |
| `27133-27142` | `31339-31342` | `unit->shipped_std && unit->module.name == "std.dylib"` checking `Library.load_table` / `resolve_table` | Bind `f.foreign_table` via `ContractRole::ForeignTable`. |
| `26923-26951`, `27133-27142` | `31569-31578` | `unit->module.name == "std.memory.arena"` (`Arena.create`/`try_create` -> `f.fresh_loan`, `ArenaList.get` -> `f.carried_view`) and `"std.dylib"` (`Library.symbol` -> `f.foreign_symbol`) | Bind `f.fresh_loan`, `f.carried_view`, `f.foreign_symbol` from `ContractRole` / `contract_items`. |

## 4. Remaining Sync Checklist for Part 2

- Update `src/parser.cpp:1693` (`directive_attachable()`) so `word == "unsafe" && next == "interface"` admits `@runtime::lang_item`, and update `tests/test_lang_item_inventory.py:43` with `(?:unsafe\s+)?`; then add `LangItem::Region` / `LangItem::StableList` and attach `@runtime::lang_item("Region")` / `@runtime::lang_item("StableList")` on `Region` and `StableList`.
- Extend `checker.cpp:bind_reflect_item` (or unified `bind_function_lang_item`) to accept `contract_items` markers and remove the `std.memory.arena`, `std.dylib`, `std.thread`, `std.jobs` string compares above.
- Implement `NoDrop` & `Owned` structural bounds in `checker.cpp:resolve_bounds` / `check_bounds` (`!needs_cleanup()`, `!borrows && !ref_struct`) and `Unique<T>` structural capability rule (`!Copy`, `!Plain`, `!Zeroable`, conditional `Transfer`/`Share`/`ReloadSafe`).
- Add `@runtime::lang_item("region_create")` generic helper `pub fn create<R: Region, ref T: NoDrop>(region: &R, value: T): &mut T` (and `try_create`) in `std::memory::core` once `fresh_loan` + `NoDrop` are bound in `checker.cpp`, plus annotate `std::thread`, `std::jobs`, `std::dylib`, and `ArenaList`.
- Sync `tools/fmt-cx/layout.agni` `lang_item` choice string with `src/lang_items.hpp` (`Unique`, `Region`, `StableList`) and retire `contracts` in `tests/test_lang_item_inventory.py:90`.
- Update `runtime/debug/{crux.natvis,crux_gdb.py,crux_lldb.py}` when migrating `ArrayList<T>.ptr` to `Unique<T>`.
