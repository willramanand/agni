# L-DX.6 Design Note: `own I` + `std::any`

> Status — proposed. Reviewed at `a7137a69f`.

- **Roadmap / Design:** `L-DX.6` ([language-simplification-roadmap.md](language-simplification-roadmap.md#L352)), `D2.9` ([language-simplification-design.md](language-simplification-design.md#L342)).
- **Prereq gate:** `LC4a` ([unsafe-container-audit-lc4a.md](unsafe-container-audit-lc4a.md)) — landed.
- **Goal:** Replace `E0901` on owned interface objects (`own I`) with owned `{data, vtable}` fat handles backed by trailing vtable `[drop, size, align]` slots, `new T as own I` / `own T -> own I` boxing/coercion, `+ Transfer` opt-in, and safe `std::any` (`Any` + `downcast<T>`).

---

## 1. Current Baseline & Where `own I` Already Connects

Agni already implements owned fat-pointer closures (`own Fn(..)`, `Type::owned_closure()`):

| Component | Current state (`HEAD a7137a69f`) | Exact code site |
|---|---|---|
| Owned value interface refusal | Bare `I` (including `*type.element` inside `resolve_type` for `own I`) triggers `E0901` | `src/checker.cpp:6678-6695`, `6895-6906` |
| `Type::owned_closure()` vs `own I` | `owned_closure()` matches `form == Owner && element && element->fn_interface()` (`fn_interface()` = `form == Interface && params != nullptr`) | `src/crux.hpp:973-988` |
| `&I` referent resolution | `reference_interface(program, unit, *type.element, span)` resolves `&I` / `&mut I` to `Type::Interface` | `src/checker.cpp:886`, `6654-6661` |
| Layout & IR shape | `storage_layout`: `interface_reference() \|\| owned_closure()` -> `{16, 8}`; `ir_shape`: `types.fat_ptr_type()` (`{data: *u8, vtable: *u8}`) | `src/checker.cpp:7140-7146`, `src/lowering/types.cpp:29-35`, `src/lowering/debug_types.cpp:143-147` |
| Capability defaults | `Caps::of`: `Type::Owner` over `Interface` already sets `copyable = false, cleanup = true, share = false, transfer = (fn_interface_transfer()), reload_safe = false`; `marker_rule` rejects `Transfer`/`Share` unless `fn_interface_transfer()` | `src/crux.hpp:1244-1258`, `src/checker.cpp:2408-2415` |
| Vtable trailing release slots (D828) | `Backend::interface_reference` ALREADY appends `[drop_glue, alloc_size, alignment]` after the `N = interface->requirements.size()` method slots | `src/lowering/expressions.cpp:153-173`, `src/lowering/text_sink.cpp:471-494` |
| Release helper | `release_owned_closure` currently hardcodes `vtable_slot(table, 4, i)` (`count = 4`: `[call, drop, size, align]`) and runs from `drop_at` when `type.owned_closure()` | `src/lowering/expressions.cpp:181-205`, `src/lowering/module.cpp:423-444` |
| Dynamic call ABI | `dynamic_call` reads `count = call.dyn_interface ? call.dyn_interface->requirements.size() : 1` and extracts `{data, vtable}` | `src/lowering/abi.cpp:502-529` |

---

## 2. Semantic & Type-System Design (`own I`)

### 2.1 `Type` Predicates (`src/crux.hpp`)
- Add `bool owned_interface() const { return form == Owner && element && element->form == Interface; }` (covers both named `own I` and `own Fn(..)`), and keep `owned_closure()` for callable-specific rules (`FnOnce` consumption, `&f` coercion). Or add `erased_owner()` = `owned_interface()`; update all fat-handle checks (`storage_layout`, `ir_shape`, `debug_types`, `drop_at`, `instances.cpp`) to check `owned_interface()` instead of only `owned_closure()`.
- Add `interface_transfer()` (or reuse `Type::fn_interface_transfer()` / `interface_marker` flag on `Type::Interface`) for `+ Transfer` on `own (I + Transfer)` / `own I + Transfer`.
  - Default `own I` MUST remain `!Copy`, `!Share`, `!Transfer`, `!ReloadSafe`: passing `own I` to `thread::start` / `Channel.send` is rejected at `marker_rule` (`src/checker.cpp:2408-2414`, `E0863`).
  - With `own I + Transfer` (or `interface I: Transfer` super-bound), `Caps::of` sets `c.transfer = true`, `marker_rule` returns `true` for `MarkerKind::Transfer`, and boxing/coercion enforces `marker_type(program, concrete, MarkerKind::Transfer)` (`E0423` / `E0863` on non-`Transfer` types).

### 2.2 Type Resolution & Object Safety (`src/checker.cpp`)
1. `resolve_type` (`src/checker.cpp:6678-6695`, `Type::Owner`):
   - Before recursing `resolve_type` on `*type.element`, probe `reference_interface(program, unit, *type.element, span)`.
   - If non-null, construct `Type referent(TypeName(interface->module_name + '.' + interface->name)); referent.form = Type::Interface;` (carrying any `+ Transfer` marker on the `Interface` leaf) and return `Type::compose(Type::Owner, std::move(referent))`.
   - Note: `Type::Interface` used directly without `&` / `&mut` / `own` continues to fail at `6899` (`E0901`).
   - Object safety uses the existing `dyn_refusal(r)` (`src/checker.cpp:12787-12808`) at method-call and vtable-construction sites (`self: &Self` / `&mut Self`, non-generic, no other `Self`).
2. `dereference_one` / `Expr::Dereference` (`src/checker.cpp:12066-12077`, `23243`):
   - Reject `*x` when `x: own I` with `E0102` (same as `own Fn` at `12066`: no readable concrete referent).
3. Method calls on `own I` (`method_or_field` `12900`, `any_method` `12894`, `Expr::MethodCall` `23819`):
   - Auto-borrow `x: own I` as `&I` (for `self: &Self` methods) or `&mut I` (for `self: &mut Self` methods, requiring `x.mutable_place` -> `E0104` on immutable `let x: own I`).
   - Reuse `dyn_method(reborrowed_iface_ref, name, span)` and keep the borrow loan on the `own I` place in `borrowing.cpp`.

### 2.3 Construction, Coercion, and Borrowing (`src/checker.cpp`, `src/borrowing.cpp`)
1. **`own T -> own I` (implicit coercion in `coerce` `17030-17045` & explicit `expr as own I` / `new T { ... } as own I`):**
   - Handle BOTH `new expr as own I` (`Expr::New` whose inner `own T` immediately erases to `own I`, zero extra allocation) and `owned_place as own I` / `let x: own I = owned_val` (moving out of `owned_place` just like `owned_closure_coercion` at `13203-13218`).
   - Required checks on concrete `T = *e->type.element`:
     - `satisfies(concrete, interface)` (`E0102` / `E0423`).
     - All-owned (`Owned`) invariant: `!concrete.contains_borrow()` and `!concrete.contains_ref_struct()` (`E0207` / `storage_owned_*`, matching `resolve_type` for `own T` and `boxed_closure` at `13175-13189`).
     - Non-linear invariant: `!concrete.contains_linear()` (`diagnostic_rules::linear_storage`, matching `boxed_closure` at `13192-13198`, since dropping `own I` runs automatically without typed destruction).
     - `Transfer` invariant if target is `+ Transfer` (or `interface` requires `Transfer`): `marker_type(program, concrete, MarkerKind::Transfer)`.
   - Reuse `interface_coercion(e, target)` (`13222-13318`) with `consume` semantics for `Type::Owner` (skip the `MutableReference` check at `13229`, keep `dyn_interface`, `crux_vt$<T>$<I>` symbol naming, `field_names`, and generic `dyn_slot_calls`).
2. **`&own I -> &I` and `&mut own I -> &mut I`:**
   - Coerce `&x` (`&own I`) -> `&I` and `&mut x` (`&mut own I`) -> `&mut I` without re-boxing (same `Expr::Cast` pattern as `&f` of `own Fn` at `checker.cpp:12994` & `lowering/expressions.cpp:1334-1338`).
   - `borrowing.cpp:8368` already preserves source loans across `Expr::Cast`; ensure `e.type.owned_interface()` is included next to `e.type.owned_closure()` there and in move tracking (`checker.cpp:20694`).

---

## 3. Vtable & Lowering Plan (`src/lowering/`, `src/codegen/`)

1. **Vtable layout (`src/lowering/expressions.cpp:153-173`):**
   - For concrete `T` implementing interface `I` with `N = I.requirements.size()` requirements:
     - Slots `0..N-1`: method pointers (`""` / `null` for non-object-safe slots).
     - Slot `N`: `drop_name(T)` if `T.needs_cleanup()`, else `null`.
     - Slot `N+1`: `types.alloc_size(ir(T))` (`inttoptr` in `TextSink::vtable`).
     - Slot `N+2`: `types.alignment(ir(T))` (`inttoptr`).
   - Note: `N` can be `0` (marker/empty interface `interface Empty {}` -> 3-slot vtable `[drop, size, align]`).
   - If `T` is lowered via `&T as &I` vs `own T as own I`, both share the exact same `crux_vt$<T>$<mod>.<I>` global (`linkonce_odr` COMDAT).
2. **Release / Drop glue (`src/lowering/expressions.cpp:181-205`, `src/lowering/module.cpp:423-425`):**
   - Generalize `Backend::release_owned_closure(const Value& fat, bool drop)` -> `Backend::release_erased_owner(const Value& fat, std::size_t method_slots, bool drop)`:
     - `total = method_slots + 3`.
     - If `drop`: load `slot(method_slots)`; if non-null, `call_indirect(crux_drop(ptr), glue_slot, {data})`.
     - Load `size = ptrtoint slot(method_slots + 1)`, `align = ptrtoint slot(method_slots + 2)`; if `size != 0`, call `crux_deallocate(data, size, align, ...)`.
   - `drop_at` (`src/lowering/module.cpp:423`): dispatch `type.owned_closure() || type.owned_interface()` BEFORE `else if (type.form == Type::Owner)` (`:436`), passing `method_slots = interface_of(program, *type.element)->requirements.size()` (or `1` for `fn_interface()`).
3. **Consume-on-coerce (`src/lowering/expressions.cpp:175-177`):**
   - When `coercion.type.owned_interface()` (non-static closure/fn-ptr), extract `data` from `coercion.args[0]` (`own T` thin pointer) and call `consume(*coercion.args[0])` so the temporary/moved `own T` is NOT dropped/deallocated at source scope exit.
4. **Reachability & Instance Verdict Cache (`src/codegen/reachability.cpp`, `src/codegen/instances.cpp`):**
   - `reachability.cpp:244,669`: include `e.type.owned_interface()` alongside `e.type.owned_closure()`. In addition, when emitting/walking an `own I` coercion whose `concrete.needs_cleanup()`, record `drop_name(concrete)` (or ensure `record_type(concrete)` triggers drop-glue reachability in `reachability.cpp` / `module.cpp:755`) so `crux_vt$...`'s `drop` slot never links an un-emitted drop symbol across CGUs!
   - `instances.cpp`: include `owned_interface()` in `encode_memo_type` (`1425`, `2372`, `2561`), `can_query_storage_layout` (`4133` already allows `Type::Owner`), and `hash_impl` (`4530`, which already hashes `dyn_interface`, `field_names`, and `hash_conformance_for` when `e.args[0]->type.element` is concrete — update if `e.args[0]->type` is `Type::Owner` vs reference!).

---

## 4. `std::any` Design (`stdlib/std/any.agni`)

Build `stdlib/std/any.agni` directly over `std::reflect::{TypeId, type_id}` (`stdlib/std/reflect.agni:432-470`) and `std::memory::{allocate, deallocate, alloc::Layout}` (plus `L7.11` `consume self;`):

### 4.1 Types & Capability Guarantees
- `pub struct Any`:
  - Fields: `ptr: u8*`, `drop_fn: (fn(u8*))?`, `size: usize`, `align: usize`, `id: reflect::TypeId` (if `T` is ZST, `ptr = null` or dangling aligned, `size = 0`, `drop_fn` still runs if ZST has `drop fn`!).
  - Markers: `Any impl not Copy, not Share, not Transfer;` (or explicitly `not Copy;` and raw pointer keeps it `!Transfer + !Share`).
  - Effect of `!Transfer`: handing `Any` to `thread::start`, `Channel.send`, or any `+ Transfer` API is rejected at compile time (`E0863`).
- `pub struct TransferAny` (companion for cross-thread erased values):
  - `TransferAny.new<T: Owned + Transfer>(value: T): TransferAny` (`TransferAny impl unsafe Transfer, not Copy, not Share`).
  - Attempting `TransferAny.new(non_transfer)` (e.g. capturing `Cell<i32>` or `Shared<i32>`) is rejected at compile time (`E0863`).

### 4.2 API & Single-Drop Downcast Protocol
- `pub fn Any.new<T: Owned>(value: T): Any`:
  - Wait on `LC5`/`L-OWN.6`: `T: Owned` forbids borrowing locals/views inside `Any`. Also reject `linear` `T` (`!T.is_linear` / `NoDrop` check if needed, or allocator boxes `own T` / `allocate(size_of::<T>(), align_of::<T>())` + move-init + typed `drop_shim<T>(raw: u8*)`).
  - Note: boxing `value` via `own T` + `into_raw` / `Uninit<T>` avoids manual size/align math and reuses `crux_allocate`/`crux_deallocate`.
- `pub fn Any.is<T>(self: &Self): bool` -> `return self.id == reflect::type_id<T>();`
- `pub fn Any.downcast_ref<T>(self: &Self): (&T)? from self`
- `pub fn Any.downcast_mut<T>(self: &mut Self): (&mut T)? from self`
- `pub fn Any.downcast<T>(self): T?` (consuming `self`):
  1. **Mismatch (`self.id != reflect::type_id<T>()`):** return `null`. Normal end-of-scope cleanup runs `drop fn Any(self: &mut Self)` -> calls `drop_fn(ptr)` + frees block (**1 drop**).
  2. **Match (`self.id == reflect::type_id<T>()`):**
     - `unsafe`: move `T` out via `ptr_read<T>(self.ptr as T*)` (zero drop of moved value), free the raw heap block (`deallocate` only, WITHOUT calling `drop_fn`), then execute `consume self;` (`L7.11`) to skip `drop fn Any`!
     - Caller receives `T?` owning the moved `T`, which drops once when `T?` leaves scope (**1 drop**).
- `pub fn Any.try_downcast<T>(self): Result<T, Any>`:
  - On match: move `T` out, free block, `consume self;`, return `ok(move val)`.
  - On mismatch: return `err(move self)` (**0 drops**; ownership returns intact).

---

## 5. Verification Matrix (for implementation PR)

1. **Former `E0901` cases:** `let x: own MyIface = new Impl { ... } as own MyIface;` + heterogeneous `ArrayList<own MyIface>` (`stdlib` / user types) compile and dispatch both `&Self` and `&mut Self` methods dynamically.
2. **Object-safety / safety boundaries:** non-object-safe method (`self: Self` / generic method / `Self` arg or return) rejected via `dyn_refusal` (`E0421`); `*own_iface` rejected (`E0102`); borrowed/ref-struct/linear `T` rejected in `new T as own I` and `Any.new<T>`.
3. **`Transfer` rejection:**
   - Default `own I` and `Any` rejected by `thread::start` / `Channel.send` (`E0863`).
   - Non-`Transfer` concrete type rejected by `new x as own (I + Transfer)` and `TransferAny.new(x)` (`E0863`).
   - `Transfer` concrete type accepted with `own (I + Transfer)` / `TransferAny` across `thread::start`, dropped cleanly on worker thread.
4. **Drop-count checks (must all assert `drops == 1`):**
   - `own I` dropped directly at scope exit (`DropCounter` increments once).
   - `own I` moved into container / returned / popped and dropped -> `drops == 1`.
   - `Any.new(DropCounter)` -> successful `downcast<DropCounter>()` -> `drops == 0` inside `downcast`, `drops == 1` after returned `DropCounter?` drops.
   - `Any.new(DropCounter)` -> failed `downcast<OtherType>()` -> `drops == 1` inside `downcast` (released once when `Any` drops).
   - `Any.new(DropCounter)` -> failed `try_downcast<OtherType>()` -> `drops == 0`, then `drops == 1` when returned `err(any)` drops.
5. **Dual backend & incremental checks:** run tests on both `--emit-obj` / LLVM and C/Win64 paths, plus CGU-split reachability (`drop_name(concrete)` emitted across module boundaries).
