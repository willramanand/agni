# Ownership Ergonomics & Deref Design: L-OWN.5, L-OWN.6, L-OWN.7, L7.2

> Status — implemented. Reviewed at `930bfb95e`.

Concrete implementation designs, file maps, and verification gates for Phase 2 ownership and deref
rows ([design §D2](language-simplification-design.md#d2-ownership-and-borrowing-ergonomics),
[roadmap §5](language-simplification-roadmap.md#5-phase-2--ownership-and-borrowing-ergonomics)).

---

## 1. L-OWN.5 — Instance-Level Borrowedness & Std Twin Consolidation

### Design
Today a `ref struct W<ref T>` marks the declaration itself as borrowed (`checker.cpp:30515`,
`crux.hpp:561,2592`), so even `W<u32>` cannot be stored inside an owned struct (`E0207`), forcing
`stdlib/std/io` and collections to keep separate borrowed/owned twins.

1. **Instance-Level `contains_borrow`**:
   - Compute `Type::contains_borrow()` (`src/checker.cpp`, `src/crux.hpp`) from the **concrete
     instance**:
     - Reference / slice (`&T`, `&mut T`, `Slice<T>`, `SliceMut<T>`): true.
     - Structural `Nominal` (`Structure`, `Enumeration`, tuple): true iff any field's substituted
       type satisfies `contains_borrow()` (including generic argument substitution!).
     - Closure / `Fn*` interface / boxed capture: true iff any captured/carried type borrows.
     - Opaque pointer (`T*`, `Uninit<T>`, `AtomicBlock<T>*`): stays non-borrowed unless explicit
       `ref` / L-OWN.6 propagation requires otherwise (gated on LC4a audit).
   - `ref` keyword rules:
     - **Required & checked** ONLY on `pub` struct/enum declarations whose *literal* fields hold
       borrowed types (`&T`, `&mut T`, `Slice*`, literal `ref struct`) — omitting `ref` emits an
       error + fix-it adding `ref`.
     - Drop `ref` from generic type parameter heads (`<ref T>` migration sweep) and private types
       (private types derive borrowedness structurally per instance without writing `ref`).
2. **Std Twin Merge (`BufReader` / `SliceReader`)**:
   - Inspect `stdlib/std/io/buffered.agni` (`BufReader<R: Read>`, `:131`) and
     `stdlib/std/io/stream.agni` (`SliceReader`, `:58`): once `BufReader<R>` supports borrowed `R`
     instances (`BufReader<SliceReader>` or `BufReader<&mut File>`) when instantiated with a
     borrowed `R` while staying owned for `BufReader<File>`, separate owned vs borrowed reader
     wrappers collapse into one generic `BufReader<R: Read>` (similarly across iterator/reader
     adapters).
3. **E0207 Diagnostics & Heap Audit**:
   - Update all `E0207` sites (`src/diagnostic_rules.hpp:44-50`, `src/checker.cpp`,
     `src/borrowing.cpp`) to name the specific field or generic type argument that causes the
     instance to borrow.
   - Verify invariant: every `stdlib/std` unsafe allocation/pinning/box path that rejected
     `contains_borrow()` continues checking `type.contains_borrow()` per instance so no borrowed
     value ever reaches heap `new`/`own` storage.

### File Map
| File | Hook / Symbols | Change |
|---|---|---|
| `src/crux.hpp`, `src/checker.cpp` | `Type::contains_borrow()`, struct/enum declaration check (`:13003`, `:30515`), `instantiate_structure` | Derive `contains_borrow` over substituted fields + generic args; enforce `ref` only on `pub` literal-loan types + fix-it |
| `src/borrowing.cpp`, `src/borrow_results.hpp` | `Value` / `storage.borrowed(...)` (`borrow_results.hpp:169`), `ref_struct` parameter paths | Key loan tracking on instance `type.contains_borrow()` rather than declaration marker alone |
| `src/lint.cpp` | Redundant `ref` on private/generic-only structs | Optional fix-it removing unnecessary `ref` |
| `stdlib/std/io/buffered.agni`, `stdlib/std/io/stream.agni` | `BufReader<R>`, `SliceReader` | Verify/consolidate generic adapters for both owned and borrowed `R` instances |

### Verification Gate
- Probes `ownership/p09` r1–r3 accept `W<u32>` in owned structs/heap and reject `W<&u32>` with
  `E0207` naming the borrowed argument.
- Pub literal-loan struct without `ref` emits diagnostic + fix-it.
- All LC4a heap/owner safety checks pass (`test_compiler.py` + `BufReader` borrowed/owned tests).

---

## 2. L-OWN.6 — Prototype Borrowed Generic Parameters & `Owned` Bound (LD-017)

### Design
Per LD-017, implement L-OWN.6 as an evidence-gated prototype behind the LC4a container audit
(`docs/architecture/unsafe-container-audit.md`) and L4.1 borrow-work ceiling (`<= +5%`).

1. **Default-Borrowable Type Parameters + `Owned` Bound**:
   - Every generic type parameter `T` and associated type `type Item;` admits borrowed types by
     default (equivalent to current `<ref T>` / `ref type`).
   - New derived capability bound **`Owned`** (SC §2: satisfied iff `!type.contains_borrow()` after
     generic substitution):
     - Heap/thread/global/shared-owner constructors and interfaces (`own T` via `new`,
       `Shared<T>`, `AtomicShared<T>`, `Mutex<T>`, `RwLock<T>`, `Once<T>`, `thread::start`,
       `jobs::Handle`, `Store<T>`, `Arena.create`, type-erased boxes from LC4a § Executive summary)
       add `T: Owned`.
     - Scoped thread APIs require `Transfer` (+ `Share` for `&`), NOT `Owned`.
     - Local growable/inline containers (`ArrayList<T>`, `InlineList<T, N>`, `SmallList<T, N>`,
       `Deque<T>`, `Map<K, V>`, `OrderedMap<K, V>`, `OrderedSet<T>`, `Frozen*`, `BinaryHeap<T>`)
       propagate `contains_borrow` from their type arguments (`ArrayList<StringView>` is borrowed
       locally and rejected in owned structs/heap via `E0207`, never requiring `T: Owned` for local
       use!).
2. **Generic Body Checking & Instantiation**:
   - Generic templates run borrow checking once parametrically using existing `<ref T>` rules
     (`checker.cpp:32565`, `borrowing.cpp` `borrow_results.hpp:585`).
   - Storing an unguarded `T` in heap `new`/`own`, globals, or escaping owners emits an error inside
     the **generic body** (`"type parameter 'T' needs 'Owned' because ..."`), moving errors from
     the caller (`E0204`) to the library declaration.
   - `instantiate_type` / conformance checks enforce `T: Owned` via `!arg.contains_borrow()`.
   - Keep `<ref T>` deprecated with fix-it rewrite during migration before removal.

### File Map
| File | Hook / Symbols | Change |
|---|---|---|
| `src/crux.hpp`, `src/parser.cpp` | `GenericParam::ref` (`:1573`), `AssociatedType::ref` (`:2743`), bound parser | Parse `Owned` bound; transition `ref` parameter modifier to deprecated/no-op with migration fix-it |
| `src/checker.cpp` | `instantiate_*`, `bound_check`, `type` arg validation (`:4669`, `:32565`), `Caps` (`SC §2`) | Admit borrowed args by default; check `Owned` (`!contains_borrow()`) at instantiation; require `Owned` inside template bodies storing `T` into `new`/globals/unbounded owners |
| `src/borrowing.cpp`, `src/borrow_results.hpp` | `storage.borrowed(...)` (`borrow_results.hpp:169,585`), generic-body escape rules | Enforce generic-body loan containment; ensure `contains_borrow` propagates through `ArrayList`/`Uninit` wrappers listed in `unsafe-container-audit.md` |
| `stdlib/std/**` (per LC4a) | `sync/*`, `thread.agni`, `collection/*`, `memory/arena.agni`, `sql/*` | Add `Owned` bounds to all 22 heap/erased/cross-thread owner families audited in LC4a; propagate `contains_borrow` on local containers |

### Verification Gate
- **Borrow-work A/B gate (passed)**: true before-vs-after measurement on identical `scripts/gen_project.py --shape vortex --seed 1` (`1,512` files / `771,676` lines, `agni build --manifest-path crux/app/crux.toml --offline --timings`, isolated cold cache, `AGNI_DAEMON=off`, `AGNI_STD_CACHE=off`, `CRUX_INTERNAL_RECHECK_INSTANCES=off`):
  - Pre-L-OWN.5/6 (`a7c242274`): `borrow_work = 21,036,625`, `borrow_runs = 90,617`, `instances_created = 11,825`.
  - Post-L-OWN.5/6 (`b18bae8d2`): `borrow_work = 21,036,625` (`+0.0000%`, `<= +5%` gate passed), `borrow_runs = 90,617` (`+0.0000%`), `instances_created = 11,825`.
  - Note: on HEAD `dd759619a`, the same `recheck_off` cold run reports `borrow_work = 24,116,719` / `borrow_runs = 124,189` due to subsequent Phase 2/6 features (`L-DX.7`, `L7.2`, etc.), not `L-OWN.5`/`L-OWN.6`.
- Probes `ownership/p09` r4–r6 pass; `tests/test_l_own_6_borrowed_generics.py` (`e4c30498b`, `5514bff1a`) verifies `thread::start` borrowed closure rejection (`E0204`), `ArrayList<StringView>` (`E0213`), and explicit `<T: Owned>` rejections (`E0102`) alongside owned `i32`/`String`/`BufReader<File>`.
- `tests/test_l_own_5_borrowedness.py` (`5514bff1a`, `bee25c23d`) verifies per-instance `Wrap<u32>` owned vs `Wrap<&u32>`/`Wrap<SliceReader>` `E0207`, opaque/parametric view preservation (`ErasedOp<i32>`, `OpaquePtrView<u32>`), and mixed raw-pointer templates (`MixedView<ref T>`) staying borrowed across all instances.

---

## 3. L-OWN.7 — Redundant-`from` Lint & Union Default for Multi-Input Functions

### Design
Currently `checker.cpp:12486-12495` defaults methods to `from self`, free functions with one
borrowed input to that parameter, and free functions with `>= 2` borrowed inputs require an explicit
`from` clause (`E0212` `borrow.ambiguous-result` in `diagnostic_rules.hpp:84`). Audit §8 counted
527 bare `from self` clauses (528 elidable overall).

1. **Step 1 — Redundant-`from` Lint (`W0933`) + Fix-It**:
   - In `src/lint.cpp`: flag `Function` declarations whose explicit `borrow_from` + `borrow_from_more`
     equals the language default (`self` for receiver methods when `parameters[0].type.contains_borrow()`,
     or the single borrowed input for 1-input free functions; and after Step 2, the full set of
     borrowed inputs for multi-input free functions).
   - Provide an empty-replacement fix removing the redundant `from ...` clause for `agni fix`.
2. **Step 2 — Union Default for `>= 2` Borrowed Inputs**:
   - In `src/checker.cpp` (`resolve_fn_signature` / `requirement_borrow_sources` `:12456-12496`, plus
     closure signature checking `:15928`):
     - When `f.result.contains_borrow()` and no `from` is written on a free function with `>= 2`
       borrowed parameters (ignoring receiver methods, which continue defaulting to `self`):
       populate `f.borrow_source` = first borrowed param index and `f.borrow_sources_more` = all
       borrowed param indices (`checker.cpp:12477`, `:14837`).
     - Update caller diagnostics in `src/borrowing.cpp` when a conflict occurs via a defaulted multi-input
       fn (`"result may borrow 'a' and 'b' (default: every borrowed input); write `from b` on `<callee>` to narrow"`).
     - Explicit `from x` or `from x, y` continues overriding and narrowing; invalid/non-borrowed
       `from` targets remain rejected (`borrow.invalid-input`).

### File Map
| File | Hook / Symbols | Change |
|---|---|---|
| `src/diagnostic_index.inc`, `src/diagnostic_rules.hpp`, `docs/manual/13-diagnostics.md` | `W0933` (`redundant-from`) | Register `W0933` for `src/lint.cpp` |
| `src/lint.cpp` | Per-function checks in `Linter` / `lint()` | Detect default-matching `from` clauses (`f.borrow_source` / `f.borrow_sources_more`) and attach fix-it span covering `from ...` |
| `src/checker.cpp` | `requirement_borrow_sources` (`:12456`), function signature `from` resolution (`:14789-14840`), `E0212` sites | Compute union of all borrowed inputs when `from` is omitted on free functions (while preserving receiver default `from self`) |
| `src/borrowing.cpp` | Conflict notes at `Call` loan origin reporting | Note defaulted union inputs and narrowing `from` fix suggestion on `E0202` |
| `docs/manual/06-borrowing.md` | Manual ch6:4 | Update documented default rule ("from receiver; else union of borrowed inputs; `from` narrows") |

### Verification Gate
- Probes `ownership/p10` f1–f6 + union test: omitted `from` keeps both inputs borrowed; explicit
  narrowing `from b` releases `a` cleanly; false explicit `from` still fails.
- `agni fix` sweep removes only redundant `from` clauses without altering any multi-input behavior.

---

## 4. L7.2 — `Deref` & `DerefMut` (Receiver + Field Access Only)

### Design
Introduce controlled smart-pointer/wrapper transparency without implicit locking or hidden value
conversions (rules N5, N8):

1. **Std Interfaces (`stdlib/std/ops.agni`)**:
   - Add two lang-item interfaces (`@runtime::lang_item("Deref")` and `@runtime::lang_item("DerefMut")`):
     - `pub interface Deref { ref type Target; fn deref(self: &Self): &Self.Target from self; }`
     - `pub interface DerefMut { type Target; fn deref_mut(self: &mut Self): &mut Self.Target from self; }`
       (`DerefMut` requires `Deref` or specifies matching `Target`; in L-OWN.6 `Target` is
       borrowable without `ref type`).
   - **Explicit boundary (N5)**: NEVER implement `Deref` / `DerefMut` on `Mutex<T>` / `RwLock<T>`
     (locks return guards explicitly; never auto-`.lock()`). Guards (`MutexGuard<T>`,
     `RwLockReadGuard<T>`, `RwLockWriteGuard<T>`) and `own`/wrapper types may implement `Deref` /
     `DerefMut`.
2. **Checker Resolution (Receiver + Field Access ONLY)**:
   - Generalize `dereference_one` / member lookup / method lookup (`src/checker.cpp:11948`, field
     lookup, `find_method`) with a bounded deref chain when an expression `e` accesses `.field` or
     calls `.method(...)`:
     - **Own types / methods win**: ALWAYS check `e.type`'s inherent fields, inherent methods, and
       in-scope interface impls BEFORE attempting a `Deref` / `DerefMut` step!
     - If not found on `e.type`, check `Deref` / `DerefMut` conformance on `e.type` (mutability
       chosen by context: `DerefMut` if field write/`&mut` place or `&mut self` method; `Deref`
       otherwise; **no deref coercion on arbitrary function arguments or return types** in L7.2 —
       receiver + field access only per spec).
     - Bound chain length (e.g. max 8 steps) to prevent cycles; reject ambiguous inherent/deref or
       multi-interface method collisions (`E0416` / ambiguity error).
     - Desugar each step into explicit `Expr::MethodCall` (`Deref.deref` / `DerefMut.deref_mut`) +
       `Expr::Dereference` so `borrowing.cpp` and `lowering` see standard `from self` reference
       borrows with zero special borrow rules!
3. **Shadow Lint & LSP Hover**:
   - Emit lint (`W0934` in `src/lint.cpp`) when a wrapper type defines an own method/field that
     shadows a member of its `Deref.Target` (`shadow-deref-member`), preventing accidental method
     hijacking (`Rc`/`Guard` `.clone()` vs target `.clone()`).
   - Record deref-step metadata on AST / resolution spans so `src/lsp/features_navigation.cpp`
     displays each implicit `.deref()` / `.deref_mut()` hop on hover (receiver & field target).

### File Map
| File | Hook / Symbols | Change |
|---|---|---|
| `stdlib/std/ops.agni` | After `BitNot`/`Eq` (`:100+`) | Define `@runtime::lang_item("Deref")` and `@runtime::lang_item("DerefMut")` |
| `stdlib/std/sync/mutex.agni`, `rwlock.agni` | Guard types (`MutexGuard`, `RwLock*Guard`) | Implement `Deref` / `DerefMut` on guards (never on `Mutex`/`RwLock` itself) |
| `src/lang_items.hpp`, `src/crux.hpp` | `LangItem`, `Expr` hover/step annotation | Register `Deref` / `DerefMut` lang items; tag synthesized deref hop calls for LSP hover |
| `src/checker.cpp` | Field lookup (`:11971`), `find_method`, `dereference_one` (`:11948`) | Bounded own-first deref hop lookup for `.field` and `.method(...)`; ambiguity check; explicit AST desugaring |
| `src/lint.cpp`, `src/diagnostic_index.inc` | Method/field shadow check (`W0934`) | Warn when a `Deref`/`DerefMut` implementor shadows a `Target` method/field |
| `src/lsp/features_navigation.cpp` | Hover formatting | Render implicit `Deref` / `DerefMut` step chain when hovering resolved field/method |

### Verification Gate
- Guard/wrapper `.field` and `.method(...)` resolve through `Deref` / `DerefMut`; writing through
  read-only `Deref` rejects cleanly; `Mutex<T>.field` rejects (no auto-`.lock()`).
- Wrapper's own method beats `Target` method and triggers shadow lint; ambiguous candidates reject;
  LSP hover tests assert displayed deref hop steps.
