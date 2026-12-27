# Unsafe container, erased owner, and cross-thread handoff audit (LC4a)

> Status — proposed. Reviewed at `3005c8371`.

Audit for **LC4a** ([roadmap](language-simplification-roadmap.md#4-phase-1--foundational-simplification),
[SC §9](structural-capabilities.md#9-trust-audit-lc4--l92--l94),
[LD-017](language-decision-ledger.md#user-decisions-on-2026-12-12)).
Required gate before enabling borrowed generic parameters (`L-OWN.5`, `L-OWN.6`)
or owned interface objects (`L-DX.6`).

## Executive summary

1. **Three concrete soundness gaps found in `stdlib/std` cross-thread / lifetime contracts (Phase 1 remediations landed):**
   - **`MySqlConnector` (`stdlib/std/sql/mysql/conn.agni`) + `CompressCodecBox` (`stdlib/std/sql/mysql/packet.agni:408-418`):**
     `MySqlConnector` previously asserted `impl unsafe Share` while holding
     `cfg.compress_codec: CompressCodecBox?` whose constructor requires
     `Transfer` without `Share`. **Fixed in `mysql/conn.agni`:** `MySqlConnector`
     now extracts `cfg.compress_codec` into `codec: Mutex<CompressCodecBox?>`
     (setting `base.compress_codec = null`), locks `self.codec` during
     `connect`, and updates `/// SAFETY` documentation.
   - **`ResponseBody` (`stdlib/std/http/message.agni`) + `H2SendUpgradeCb` (`stdlib/std/http/h2.agni`) + `H3DoneItem` (`stdlib/std/http/h3.agni`):**
     `ResponseBody` previously asserted `impl unsafe Transfer` despite
     `.stream` (`ChunkProducer`) and `.upgrade` (`UpgradeCallback`) lacking `+ Transfer`.
     **Fixed in `http/message.agni`, `http/h2.agni`, `http/h3.agni`, `websocket/server.agni`:**
     Removed `impl unsafe Transfer` from `ResponseBody`; changed `ResponseBody.stream`
     and `ResponseBody.upgrade` to hold `TransferChunkProducer` and
     `TransferUpgradeCallback` (`Response` and `ResponseBody` are now structurally
     `Transfer`); updated `Response.chunked`/`chunked_transfer` and
     `Response.upgrade`/`upgrade_transfer` to retain the `Transfer*` wrappers without
     unwrapping; removed `H2SendUpgradeCb impl unsafe Transfer` (`h2.agni` takes
     `TransferUpgradeCallback`) and removed `H3DoneItem impl unsafe Transfer` (`h3.agni`).
   - **`RawUpgradeAdapter` (`stdlib/std/http/websocket/transport.agni`):**
     `RawUpgradeAdapter` previously declared `impl unsafe Transfer` and exposed
     `pub fn from_ref(&mut UpgradeStream)` without lifetime binding. **Fixed in
     `websocket/transport.agni`:** Removed `impl unsafe Transfer` (`!Transfer + !Share`)
     and narrowed `RawUpgradeAdapter.from_ref` visibility to `pub(std) fn`.
2. **Gate on `L-OWN.6` (`T: Owned` default flip):**
   Every generic container or erased/thread-handoff wrapper below stores `T`
   behind raw pointers (`T*`, `Slot<T>*`, `u8*`), `Uninit<T>`, or heap/atomic
   blocks (`AtomicBlock<T>*`, `Packet<R>*`). Under LD-017:
   - **Heap/shared/erased/cross-thread owners** (`AtomicShared<T>`, `AtomicWeak<T>`,
     `Shared<T>`, `Weak<T>`, `Mutex<T>`, `RwLock<T>`, `Once<T>`, `Channel<T>`/`Ring<T>`,
     `JoinHandle<R>`, `jobs::Handle<R>`, `Store<T>`, `Arena.create<T>`,
     `AllocRef.shared<A>`, `WireConn.new<D>`, `WireConnector.new<C>`,
     `AsyncWireConn.new<D>`, `AsyncStreamBox.new<S>`, `AsyncUnitBox.new<O>`,
     `StreamBox.new<S>`, `CompressCodecBox.new<C>`, `Registry<L>`) **MUST**
     require `Owned` on their type parameter (either on the struct/interface or
     the constructor) so borrowed values cannot outlive their loan scope.
   - **Local-only growable/inline containers** (`ArrayList<T>`, `InlineList<T, N>`,
     `SmallList<T, N>`, `Deque<T>`, `Map<K, V>`, `OrderedMap<K, V>`,
     `OrderedSet<T>`, `FrozenList<T>`, `FrozenMap<K, V>`, `FrozenSet<K>`,
     `BinaryHeap<T>`) **MUST** either propagate `contains_borrow` from their
     type arguments (so `ArrayList<StringView>` is a borrowed local instance and
     cannot be stored in an owned struct or returned past its loan) **or**
     require `T: Owned`.

---

## 1. Unsafe generic containers (`stdlib/std/collection`, `stdlib/std/memory`)

| Type & file | Storage & escape points | Destructor & element drop order | Thread affinity & bounds | `L-OWN.6` (`Owned`) & required tests |
| --- | --- | --- | --- | --- |
| `ArrayList<linear T>` (`stdlib/std/collection/array_list.agni:33-50, 1033-1067`) | Heap `ptr: T*`, `alloc: AllocRef`; `index`/`as_slice` return loans `from self`; `into_iter` / `pop` / `swap_remove` move `T` out | `drop fn` (`:1065`) calls `drop_range_and_free`: `drop_in_place` forward `0..count`, then `alloc.free`. Linear `T` requires `destroy_empty` | `T: Share` → `Share`, `T: Transfer` → `Transfer`, `T: ReloadSafe` → `ReloadSafe` | Derive `contains_borrow` from `T` (so local `ArrayList<StringView>` works, owned struct field rejected) or require `T: Owned`. Tests: `ArrayList<NonTransfer>` fails thread handoff; `ArrayList<Owned>` valid; drop-count verifies `0..count` order |
| `ArrayListIntoIter<T>` (`array_list.agni:601-605`) | Owns remaining range of `ptr: T*` + `alloc: AllocRef` | `drop fn` drops remaining `index..count` in forward order, then frees block | `T: Transfer` → `Transfer`, `T: ReloadSafe` → `ReloadSafe` | Same `contains_borrow(T)` / `Owned` rule as `ArrayList<T>`. Test: partial iteration drop count |
| `InlineList<linear T, const N>` (`stdlib/std/collection/inline_list.agni:24-36, 289-304`) | Inline `data: Uninit<T[N]>`, `length: usize`; `elem_ptr` transmutes pointer (`from self` on views) | `drop fn` (`:294`) runs `drop_in_place` forward `0..length`, zeroes `length`; linear `T` uses `destroy_empty` | `T: Share`, `T: Transfer`, `T: ReloadSafe` | `Uninit<T[N]>` hides `T` from structural `contains_borrow` unless propagated from `T`. Test: partial fill drop count; non-`Transfer` rejection |
| `SmallList<linear T, const N>` (`stdlib/std/collection/small_list.agni:25-40, 464-490`) | Inline `Uninit<T[N]>` + spilled `heap_ptr: T*` + `alloc: AllocRef`; never self-referential | `drop fn` (`:469`) runs `drop_in_place` forward `0..count`, then frees `heap_ptr` if spilled; linear `T` uses `destroy_empty` | `T: Share`, `T: Transfer`, `T: ReloadSafe` | Propagate `contains_borrow` from `T` across both inline and spilled paths. Test: spill transition drop count; non-`Transfer` rejection |
| `Deque<T>` (`stdlib/std/collection/deque.agni:26-42, 756-775`) | Ring buffer `ptr: T*`, `head`, `count`, `room`, `alloc` | `drop fn` (`:756`) reads & drops `0..count` front-to-back (`phys(i)`), then `alloc.free` (does not support `<linear T>`) | `T: Share`, `T: Transfer`, `T: ReloadSafe` | Propagate `contains_borrow` from `T` (or `T: Owned`). Test: wrapped ring drop count; `DequeDrain` partial drop |
| `Map<K, V>` (`stdlib/std/collection/hash_map.agni:174-195, 1231-1242`) | Open-addressed `ctrl: u8*`, `slots: KeyValue<K, V>*`, `alloc` | `drop fn` (`:1231`) reads & drops live slots `0..room` in slot index order, then `free_blocks` | `K: Share, V: Share` → `Share`; `K: Transfer, V: Transfer` → `Transfer`; `ReloadSafe` | Propagate `contains_borrow` from `K, V` (or require `Owned`). Test: tombstone + resize drop count; non-`Transfer` value rejection |
| `OrderedMap<K, V>` (`stdlib/std/collection/ordered_map.agni:265-279, 1787-1789`) & `OrderedSet<T>` (`ordered_set.agni:17-28`) | Heap B-tree `root: u8*` nodes (`alloc: AllocRef`), parent pointers | `drop fn` calls `self.clear()`, recursively freeing keys/values and tree nodes (`OrderedMapDrain` drops remainder) | `K: Share, V: Share` → `Share`; `Transfer`; `ReloadSafe` | Propagate `contains_borrow` from `K, V` (or `Owned`). Test: split/merge B-tree drop count; `OrderedMapDrain` early drop |
| `FrozenList<T>`, `FrozenMap<K, V>`, `FrozenSet<K>` (`stdlib/std/collection/frozen.agni:105-118, 260-268, 304-323, 981-985`) | Immutable heap buffers `ptr: T*` / `key_buf: K*`, `val_buf: V*` + `alloc: AllocRef` | `drop fn` drops elements `0..count` in forward order, then frees typed buffers | `Share`, `Transfer`, `ReloadSafe` conditioned on `T`/`K,V` | Propagate `contains_borrow` or require `Owned`. Test: `freeze` + drop count |
| `Store<T>` & `Handle<T>` (`stdlib/std/collection/store.agni:109-122, 165-185, 705-727`) | Generational `slots: Slot<T>*` (`alloc: AllocRef`); `Handle<T>` is copyable `(raw_store_id, raw_index, raw_generation)` | `drop fn Store` (`:705`) calls `assume_init()` on `SLOT_OCCUPIED` entries `0..used`, then frees `slots` | `Handle<T>` is `Share + Transfer + ReloadSafe` (redundant `impl unsafe` per LC3); `Store<T>` conditional on `T` | **`Store<T>` MUST require `T: Owned`**: `Handle<T>` has no lifetime link to `Store`, and `Store` holds `T` across arbitrary insertions/removals. Test: `Store<StringView>` rejected (`needs Owned`); `Store<Owner>` drop count |
| `BinaryHeap<T>` (`stdlib/std/collection/binary_heap.agni:20-22`), `HashSet<T>`, `BitSet` | Wraps `ArrayList<T>` / `Map<T, u8>` / `ArrayList<u64>` | Delegates to inner container | Structural from inner container | Inherits `ArrayList`/`Map` rules cleanly |
| `FixedBitSet<const BITS>` (`stdlib/std/collection/fixed_bit_set.agni:10-21`) | Inline `words: u64[...]` | No destructor | Structural `Share + Transfer + ReloadSafe` (redundant `impl unsafe` removed in LC3) | Safe scalar inline array; no `Owned` issue |
| `Arena` (`stdlib/std/memory/arena.agni:41-58, 182-200`) | Linked `ChunkHeader` blocks via `Cell<u8*?>` + `alloc: AllocRef`; `create<T>` returns `&mut T` fresh loan | Runs **no** element destructors (`T: NoDrop`); `drop fn` frees chunk list | `Arena impl unsafe Transfer`, **never `Share`** (`Cell` bump state) | **`Arena.create<T: NoDrop + Owned>`** (and `Arena.alloc_array` if added): arena never drops `T` and holds `&Arena` loan only, so `T` must be `Owned` and `NoDrop`. Tests: `Arena` non-`Share` rejection; `create` with destructor rejected (`NoDrop`) |

---

## 2. Erased owners (`stdlib/std`)

| Type & file | Erased payload & constructor bounds | Destructor & drop path | Thread affinity & current status | Action / required tests |
| --- | --- | --- | --- | --- |
| `AllocRef` (`stdlib/std/memory/alloc_ref.agni:80-202`) | `word: usize`, `table: usize` (`0` = `Heap`, else `ByShared<A>` holding `AtomicShared<A>`) | `drop fn` (`:189`) invokes vtable `DROP_SLOT` on `ByShared<A>` | `AllocRef.shared<A: Allocator + Share + Transfer>` enforces `Share + Transfer`. Note: `table` is a code/rodata vtable pointer (not `ReloadSafe` if DLL unloads, though `usize` makes it structurally `ReloadSafe`) | Require `A: Owned` in `AllocRef.shared`; consider `impl not ReloadSafe;` if dynamic reload can unload allocator vtable. Test: `AllocRef.shared` drop-count via `AtomicShared<Counting<Heap>>` |
| `WireConn` (`stdlib/std/sql/wire/driver.agni:435-485`) & `AsyncWireConn` (`stdlib/std/sql/async_sql/driver.agni:450-500`) | `data: u8*`, `table: usize*`, `release: ReleaseFn` | `drop fn` calls `release(data)` (`release_boxed<D>`) | `new<D: ... + Transfer>` enforces `Transfer` (not `Share`); `impl unsafe Transfer` | Add `+ Owned` to `new<D>` (`D: WireDriver + Transfer + Owned` / `AsyncDriver + Transfer + Owned`). Test: non-`Transfer` driver rejected; drop count |
| `WireConnector` (`stdlib/std/sql/wire/driver.agni:497-518`) | `data: u8*`, `table: usize*`, `release: ReleaseFn` | `drop fn` calls `release(data)` | `new<C: WireConnect + Share + Transfer>` enforces `Share + Transfer`; `impl unsafe Share, unsafe Transfer` | Add `+ Owned` to `WireConnector.new<C>`. Sound for `Share + Transfer` (`MySqlConnector` `Share` soundness fixed via `codec: Mutex<CompressCodecBox?>`) |
| `StreamBox` (`stdlib/std/sql/wire/transport.agni:48-85`), `AsyncStreamBox` (`async_sql/driver.agni:56-75`), `AsyncUnitBox` (`async_sql/driver.agni:513-539`) | `data: u8*`, `table` / `poll_fn`, `release: ReleaseFn` | `drop fn` calls `release(data)` | `new` enforces `+ Transfer`; `impl unsafe Transfer` | Add `+ Owned` to `new` constructors |
| `OpaqueAsyncConnector`, `OpaqueAsyncIdle` (`stdlib/std/sql/pool.agni:100-155`) | `ptr: u8*`, `has_ptr: bool`, `drop_fn: fn(u8*)` (internal to `std::sql::pool`) | `drop fn` clears `has_ptr`, calls `drop_fn(ptr)` | `impl unsafe Transfer`; boxes `TdsConfig` / `AsyncConnection?` (`Transfer + Owned`) under `PoolState` mutex | Internal to `pool.agni`; drop-count already guarded by `has_ptr` |
| `CompressCodecBox` (`stdlib/std/sql/mysql/packet.agni:408-453`) | `data: u8*`, `table: usize*`, `release: ReleaseFn` | `drop fn` calls `release(data)` | **Fixed in `mysql/conn.agni`:** `MySqlConnector` isolates `CompressCodecBox?` inside `codec: Mutex<CompressCodecBox?>` (`base.compress_codec = null`) | **Implemented (`mysql/conn.agni`):** `MySqlConnector.of` moves `compress_codec` into `Mutex`; `connect` locks `self.codec`; `/// SAFETY` updated |
| `ErasedMetric`, `ErasedTrace` (`stdlib/std/diag/listener.agni:47-60`) | `call: own Fn(...)` constructed solely from `AtomicShared<L>` in `Registry<L: Share + Transfer>` | `drop fn` via `own Fn` | `impl unsafe Share, unsafe Transfer`; private to `diag::listener` | Add `+ Owned` to `L` in `Registry<L: Share + Transfer + Owned>`; add negative non-`Share` / non-`Transfer` listener test |
| `ResponseBody` (`stdlib/std/http/message.agni`), `h2.agni`, `h3.agni` | `.stream { produce: TransferChunkProducer }`, `.upgrade { on_upgrade: TransferUpgradeCallback }` | Drops enum/struct payload | **Fixed:** `ResponseBody` holds `Transfer*` wrappers directly (`Response` and `ResponseBody` are structurally `Transfer`); `H2SendUpgradeCb` and `H3DoneItem` `impl unsafe Transfer` removed | **Implemented (`http/message.agni`, `h2.agni`, `h3.agni`, `websocket/server.agni`):** `Transfer` enforced at `Response.chunked_transfer`/`upgrade_transfer`/`Transfer*.new`; non-`Transfer` closures rejected |
| `RawUpgradeAdapter` (`stdlib/std/http/websocket/transport.agni`) | `data: u8*`, `table: usize*` copied from `&mut UpgradeStream` | No destructor (non-owning raw fat ptr) | **Fixed in `websocket/transport.agni`:** Removed `impl unsafe Transfer` (`!Transfer + !Share`) and narrowed `from_ref` to `pub(std) fn` | **Implemented (`websocket/transport.agni`):** Cross-thread capture and external `from_ref` forging rejected by compiler; full `ref struct` rewrite deferred while `WsTransport` is an ordinary enum |

---

## 3. Cross-thread handoffs & synchronization (`stdlib/std`)

| Type & file | Shared/transferred payload | Destructor & cleanup | Thread affinity & bounds | `L-OWN.6` (`Owned`) & verification |
| --- | --- | --- | --- | --- |
| `Atomic<T>` (`stdlib/std/atomic.agni:35`) | Compiler-checked scalar atomic; `impl unsafe Share, unsafe Transfer` | None | `T` constrained to atomic primitives | Sound; no `Owned` change needed |
| `AtomicShared<linear T>` & `AtomicWeak<linear T>` (`stdlib/std/sync/arc.agni:42-61`) | `block: AtomicBlock<T>*` (atomic `strong` & `weak` counts) | Final strong release (`.release` + `.acquire`) drops `value: T` in place; final weak release frees `AtomicBlock<T>` | `AtomicShared<T: Share + Transfer> impl unsafe Share, unsafe Transfer`; `AtomicWeak<T: Share + Transfer> impl unsafe Share, unsafe Transfer` | **Require `T: Owned`** (`AtomicShared<linear T: Owned>`, `AtomicWeak<linear T: Owned>`): clones can outlive any local loan frame and move to other threads. Tests: `AtomicShared<StringView>` rejected; `AtomicShared<NonShare>` rejected on `thread::start`; drop count = 1 on multi-thread drop |
| `Shared<T>` & `Weak<T>` (`stdlib/std/shared.agni:40-48`) | `block: Block<T>*` with non-atomic `Cell<usize>` counts | Final strong drop drops `T`; final weak drop frees `Block<T>` | Neither `Share` nor `Transfer` (no `impl unsafe`; single-thread only) | **Require `T: Owned`** (`Shared<T>` cannot hold a loan because clones can outlive the loaned frame). Note: `Shared` currently rejects `ref struct` and `linear` types (`shared.agni:18`) |
| `Mutex<linear T>` & `MutexGuard<linear T>` (`stdlib/std/sync/mutex.agni:41-55, 167-175`) | `state: Atomic<u32>`, `value: InteriorMut<T>`; guard holds `&Mutex<T>` | `drop fn MutexGuard` unlocks; `Mutex` drops `T` via `InteriorMut<T>` (`into_inner` uses `Uninit<Mutex<T>>`) | `Mutex<T: Transfer> impl unsafe Share, unsafe Transfer`; `MutexGuard<T: Share> impl unsafe Share` (note: `@task::not_across_await` in D6.6 / L10.9) | Require `T: Owned` if `Mutex<T>` can hold loans sent to threads/statics, or keep `T: Transfer + Owned` (`Mutex<StringView>` blocked from `thread::start` / `static` via `Owned`). Guard stays `ref struct` (`!Transfer`, `!Owned`) |
| `RwLock<linear T>` (`stdlib/std/sync/rwlock.agni:31-46`) | `state`, `writer_notify`, `waiting_writers`, `value: InteriorMut<T>`; guards hold `InteriorMut<GuardMarker>` | Read/write guards unlock on drop; `RwLock` drops `T` | `RwLock<T: Share + Transfer> impl unsafe Share`; `RwLock<T: Transfer> impl unsafe Transfer`; guards are `!Share + !Transfer` | Require `T: Owned` for cross-thread / static storage (`RwLock<T: Transfer + Owned>`). Test: write-while-read exclusion + drop count |
| `Once<T>` (`stdlib/std/sync/once.agni:25-39, 270-276`) | `state: Atomic<u32>`, `value: InteriorMut<Uninit<T>>` | `drop fn Once` (`:270`) checks `state == COMPLETE` and drops `(*value.get_ptr()).assume_init()` | `Once<T: Share + Transfer> impl unsafe Share`; `Once<T: Transfer> impl unsafe Transfer` | Require `T: Owned` (`Once<T>` is designed for `static` / cross-thread one-time initialization). Test: init once + drop count on `COMPLETE` vs `INCOMPLETE` |
| `Ring<T>`, `Sender<T>`, `Receiver<T>`, `Channel<T>` (`stdlib/std/sync/mpsc.agni:22-36, 172-238`) | Heap `slots: T*` behind `AtomicShared<Mutex<Ring<T>>>` | `Ring` drops remaining `count` elements in FIFO order and frees `slots` | `Ring<T: Transfer> impl unsafe Transfer`; `Sender<T>` / `Receiver<T>` wrap `AtomicShared<ChannelState<T>>` | **`channel<T: Transfer + Owned>`** (inherited from `AtomicShared` + `Mutex` + `Ring`): prevents sending borrowed `T` across threads. Test: non-`Transfer` `T` rejected; queued items drop once on channel close |
| `JoinHandle<linear R>` (`stdlib/std/thread.agni:140-168`) & `thread::start` / `thread::scope` | `Packet<R>*` with atomic `refs` + `result: R?` | `release<R>` moves `R?` into `Uninit<R?>`, frees `Packet<R>`, then calls `drop_in_place()` | `JoinHandle<R: Transfer> impl unsafe Transfer`; `thread::start` requires `F: FnOnce(): R + Transfer`, `thread::scope` allows borrowed closures | **`thread::start` requires `F: FnOnce(): R + Transfer + Owned`** and **`JoinHandle<linear R: Transfer + Owned>`** under D2.2 (so a spawned detached thread can never hold a stack loan; `thread::scope` remains `Transfer` without `Owned`, joining before return). Tests: borrowed closure in `thread::start` → `"needs Owned"`; `thread::scope` with borrow → accepted |
| `Pool`, `Scope`, `Handle<linear R>` (`stdlib/std/jobs.agni:159-310`) | `PoolState` heap block (`Mutex<Queue>`, `Condvar`) + `Packet<R>*` | `Pool` signals stop, joins all workers, reads & frees `PoolState`; `Handle.release` frees `Packet<R>` then `drop_in_place()` on `R?` | `Pool impl unsafe Share, unsafe Transfer`; `Scope impl unsafe Share`; `Handle<R: Transfer> impl unsafe Transfer` | `Scope.start` joins before `Pool.scope` returns (borrowed captures allowed like `thread::scope`); `Handle<R>` requires `R: Transfer + Owned` if detached from scope or kept bounded to scope lifetime |
| `MainThread<T>` (`stdlib/std/thread.agni:566-601`) | `busy: Atomic<u32>`, `value: InteriorMut<T>` | Drops `T` via `InteriorMut<T>` | `MainThread<T> impl unsafe Share`; currently relies on `InteriorMut<T>` blocking structural `Transfer` (SC §1, probe `p07`) — **MUST add `MainThread<T> impl not Transfer;` in LC3 before LC8 relaxes `InteriorMut` `Transfer`** | Sound for `!Share + !Transfer` `T` once `impl not Transfer;` is added; require `T: Owned` if `MainThread<T>` is placed in `static` (already enforced by const-init) or heap |
| `Pool` (`stdlib/std/sql/pool.agni:197-200`), `AsyncConnection` (`async_sql.agni:1143`) | `Pool` wraps `AtomicShared<PoolInner>`; `AsyncConnection` wraps `AtomicShared<AsyncConnBox>` | `PooledConn` rolls back/drops `Connection`; `AsyncPooledConn` invokes `release_fn` | `Pool impl unsafe Share, unsafe Transfer`; `AsyncConnection` et al. are `Transfer + !Share` (pending LC3 `impl not Share;`) | `Pool` / `AsyncConnection` hold concrete `Owned` types only; `MySqlConnector` `Share` soundness fixed via `codec: Mutex<CompressCodecBox?>` in `mysql/conn.agni` |

## Required test matrix (LC4a gate before L-OWN.5 / L-OWN.6 / L-DX.6)

Every row in Sections 1–3 has an initial Phase 1 test suite in
[`tests/test_lc4a_containers.py`](../../tests/integration/test_lint_and_policy.py); remaining
`Owned`/`contains_borrow` assertions wait on `L-OWN.6` (`CMakeLists.txt` CTest
wiring deferred to Lane 3 / integration):

| Category | Required negative test | Required positive test | Required drop-count test |
| --- | --- | --- | --- |
| Generic containers (`ArrayList`, `InlineList`, `SmallList`, `Deque`, `Map`, `OrderedMap`, `OrderedSet`, `Frozen*`, `Store`) | `ArrayList<NonTransfer>` fails `thread::start` (`E0863`); `ArrayList<StringView>` rejected in owned struct (`E0207`) and `Store<StringView>` rejected (`needs Owned`) | Local `ArrayList<StringView>` / `InlineList<StringView, 4>` / `SmallList<StringView, 4>` accepted; `ArrayList<OwnedBox>` accepted across `Transfer` | Push N items with `DropCounter`, pop/remove subset, drop container; verify total drops == N (and order `0..count` for `ArrayList` / `InlineList` / `SmallList`) |
| `Arena` | `Arena` fails `Share` (`thread::scope` `&Arena` rejected); `Arena.create<HasDrop>` fails `NoDrop`; `Arena.create<StringView>` fails `Owned` | `Arena` transfers (`move arena`) between scopes/threads when no loans are live; multiple `create<Plain>` mutable refs coexist | `Arena.reset` / `drop` frees all chunks without running value destructors |
| Sync & thread handoffs (`AtomicShared`, `Shared`, `Mutex`, `RwLock`, `Once`, `mpsc`, `JoinHandle`, `MainThread`) | `AtomicShared<NonShare>` / `AtomicShared<StringView>` / `Shared<StringView>` / `thread::start` borrowing local rejected; `MainThread<NonTransfer>` rejected from `Transfer` | `Mutex<NonShareOwned>` transfers and locks; `RwLock<Share + Transfer>` shares; `thread::scope` borrows local slice | Multi-threaded `AtomicShared` / `mpsc::channel` / `JoinHandle` unclaimed result / `Once` (`COMPLETE` vs `INCOMPLETE`) drop count == 1 per value |
| Erased owners (`AllocRef`, `WireConn`, `WireConnector`, `CompressCodecBox`, `ResponseBody`, `RawUpgradeAdapter`, `ErasedMetric`) | `MySqlConnector` with non-`Share` codec rejected from `Share`; `ResponseBody.upgrade` with `Shared<u32>` capture rejected from `Transfer`; `RawUpgradeAdapter` escape out of callback rejected | `WireConnector` / `AllocRef.shared` / `Registry<L: Share + Transfer>` pass across threads when bounds hold | Boxed value destructor runs exactly once when erased wrapper drops (`AllocRef`, `WireConn`, `AsyncWireConn`, `CompressCodecBox`, `OpaqueAsyncIdle`) |

## Verification (Phase 1 LC4a batch)

- `tests/test_lc4a_containers.py` (5/5 tests pass): verifies negative compile-fail for `!Transfer`/`!Share` elements, `Response.chunked` non-`Transfer` rejection, `RawUpgradeAdapter`, `TransferChunkProducer`, and `TransferUpgradeCallback`; verifies positive runtime behavior (including cross-thread `Response` transfer) and exact destructor drop counts across `ArrayList`, `InlineList`, `SmallList`, `Deque`, `Map`, `Arena` (`Counting`), `Mutex`, `AtomicShared`, `mpsc`, `JoinHandle` (dedicated `CHILD_DROPS` atomic), `Once`, and `MySqlConnector`.
- `ctest --test-dir build-release -R "doc-examples-std|std-index|capability-graph"` (3/3 passed).
- `cruxc check -j 1` passes on all touched stdlib (`http.agni`, `message.agni`, `server.agni`, `h2.agni`, `h3.agni`, `websocket/*`, `mysql/conn.agni`) and `tests/std_os/http/*.agni` files; full native runtime linking of TLS/HTTP/MySQL binaries requires staged `lib/crux/vendor` (`aws-lc`).
