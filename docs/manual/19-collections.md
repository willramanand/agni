# Collections: `ArrayList`

`std::collection` holds the owned containers. This chapter covers `ArrayList<T>`, the growable contiguous
list, alongside `std::memory::arena::Arena`, `std::hash`, `Map<K, V>`, `Set<T>`, and the broader `std::collection` family; owned text (`std::string::String`, a list of bytes that stays UTF-8) is in [chapter 3](03-types.md#owned-text-string).
A list owns its elements and its heap block, keeps the allocator that made the block as an `AllocRef`
([chapter 14](14-unsafe-raw-memory.md)), and frees both when it goes out of scope. A list writes into
its block without checking what the allocator returned, which is why your own allocator is
`impl unsafe Allocator` (`Allocator` is an `unsafe interface`, [chapter 14](14-unsafe-raw-memory.md#allocators)).

## Mental Model

Every dynamic collection in `std::collection` is built around three explicit contracts:

1. **Lazy allocation over a stored `AllocRef`**: Calling `ArrayList<T>.new()` or `Map<K, V>.new()` allocates **zero bytes**; it only records the global heap allocator (or the custom `AllocRef` passed to `.using(alloc)`). Heap memory is requested on the first growth (`push`, `insert`, `reserve`).
2. **Visible failure policy (`fn` vs `try_fn`)**: Every growing operation has two forms:
   - The plain method (`push`, `insert`, `reserve`) treats out-of-memory as unrecoverable and stops the program (`P0009`).
   - The `try_*` twin (`try_push`, `try_insert`, `try_reserve`) returns `fails AllocError` and guarantees **no partial corruption**: on failure, the collection remains intact and the un-inserted element is dropped.
3. **Borrow-checked interior access**: Indexing (`list[i]`), map lookup (`map.get(&k)`), slice views (`&list`), and `for` loops borrow the collection. Any operation that could move or reallocate its backing buffer (`push`, `insert`, `remove`, `clear`) while such a borrow is live is rejected at compile time (`E0202`), eliminating C++ iterator invalidation bugs.

### Choosing a container in `std::collection`

| Container | Layout & lookup | Key / element bounds | Best for |
|---|---|---|---|
| `ArrayList<T>` | Contiguous growable buffer | Any `T` | General lists, stacks (`push`/`pop`), slice interop |
| `Deque<T>` | Contiguous growable ring buffer | Any `T` | Queues, O(1) push/pop at both front and back |
| `BinaryHeap<T>` | Contiguous max-heap (`ops::Reverse<T>` for min) | `T: ops::Eq + ops::Order` | Priority queues, top-k selection |
| `InlineList<T, N>` / `SmallList<T, N>` | Inline `Uninit<T[N]>` (stack or spilling to heap) | `linear T` allowed | Fixed-cap no-alloc lists / small-buffer optimization |
| `Map<K, V>` / `Set<T>` | SwissTable open addressing + `SipHash13` | `K: hash::Hash + ops::Eq` | Fast O(1) average lookup without ordering |
| `OrderedMap<K, V>` / `OrderedSet<T>` | Cache-friendly B-tree (`B = 6`) | `K: ops::Eq + ops::Order` | Sorted iteration and `range(start, end)` queries |
| `FrozenList<T>` / `FrozenMap<K, V>` / `FrozenSet<K>` | Immutable compact table (linear scan `<= 8`, MPH `> 8`) | `K: hash::Hash + ops::Eq` | Read-only lookup tables built once |
| `Store<T>` / `Handle<T>` | Generational slot table + `{id, index, gen}` tokens | Any `T` | Graphs, ECS entities, cyclic references without RC |
| `BitSet` / `FixedBitSet` | Packed `u64` bit words (heap / inline) | Bit indices (`usize`) | Dense boolean sets, fast bitwise set ops |
| `std::memory::arena::Arena` | Doubling bump-allocated chunks | No destructors (`E0102`) | Bulk temporary values freed together on `reset()` |

## Why This Design

- **Stored `AllocRef` instead of a generic allocator parameter (`Vec<T, A>`)**: Baking an extra allocator type parameter into `ArrayList<T, A>` splits APIs into incompatible types whenever two callers use different allocators. Storing `AllocRef` inside the container lets `ArrayList<String>` accept `Heap`, `Counting`, or a custom pool uniformly behind one type.
- **Process-seeded `SipHash13` by default (`Map.new()`), explicit `with_seed(k0, k1)` for determinism**: Unseeded hashes let untrusted input trigger O(n^2) bucket collisions (HashDoS). `Map.new()` lazily fetches a per-process 128-bit key from the OS CSPRNG (only linked if a program actually creates a default-seeded map), while `Map.with_seed(k0, k1)` gives deterministic hashing for tests.
- **Why `Hash.hash` takes `&mut SipHash13` directly**: Interface methods in Agni cannot declare their own type parameters (`E0901`), so standardizing `Hash` on `&mut SipHash13` keeps hashing zero-overhead and uniform across `Map`, `Set`, and `hash_one`, while `std::hash::Hasher` remains available for custom streaming hashers.
- **Why `Arena.create` forbids types with destructors (`E0102`)**: A bump arena resets in O(1) by rewinding its chunk cursors without maintaining a destructor list. Rejecting destructor-bearing types at compile time makes resource leaks impossible instead of silently skipping `drop fn`.

## Coming from C / C++ / Rust

| Concept | C / C++ | Rust | Agni |
|---|---|---|---|
| Growable array | C: `realloc` buffer; C++: `std::vector<T>` | `Vec<T>` | `ArrayList<T>` (`new()` or `using(alloc)`) |
| OOM handling | `malloc` returns `NULL`; `std::vector` throws `bad_alloc` | `push` aborts; `try_reserve` returns `Result` | `push` panics (`P0009`); `try_push` returns `fails AllocError` |
| Iterator invalidation | Undefined behavior (`std::vector::push_back`) | Compile-time borrow error | Compile-time borrow error (`E0202`) |
| Hash map & hasher | `std::unordered_map` (node-based, `std::hash`) | `HashMap<K, V>` (SwissTable, SipHash-1-3) | `Map<K, V>` (SwissTable 8-byte SWAR groups, `SipHash13`) |
| Ordered map | `std::map` (red-black tree) | `BTreeMap<K, V>` | `OrderedMap<K, V>` (B-tree, `Bound` ranges) |
| Custom allocators | `std::pmr::polymorphic_allocator` | `allocator_api` (`Vec::new_in`) | `AllocRef` stored inside container (`.using(alloc)`) |
| Bump arena | Custom arena + placement `new` | `bumpalo::Bump` (`Copy` or `Drop` caveats) | `std::memory::arena::Arena` (forbids destructors: `E0102`) |

| Job | `ArrayList<T>` |
|---|---|
| make one | `ArrayList<T>.new()` (global heap), `ArrayList<T>.using(alloc)` (any `AllocRef`) |
| size | `len()`, `capacity()`, `is_empty()`, `allocator()` |
| add | `push(v)`, `try_push(v)`, `push_within_capacity(v)`, `insert(i, v)`, `try_insert(i, v)` |
| make room | `reserve(n)`, `try_reserve(n)`, `shrink_to_fit()` |
| take out | `pop(): T?`, `remove(i): T`, `swap_remove(i): T`, `truncate(n)`, `clear()` |
| read / write | `list[i]`, `list[i] = v`, `&mut list[i]` (bounds-checked, `P0006`) |
| views, bulk | `&list` / `list.as_slice()`, `&mut list` / `list.as_mut_slice()` (any `T`), `list.extend_from_slice(view)` (`T: Copy`) |
| compare | `a == b`, `a != b` (`T: ops::Eq`) |

The operations that grow the block come in pairs: the plain form stops the program when the allocator
fails, the `try_` form returns the `AllocError` and leaves the list as it was ([When allocation
fails](#when-allocation-fails)). Nothing is allocated until the first push, and a zero-sized `T` never
allocates at all.

## Growing, indexing, popping

`std::collection::ArrayList<T>` is a contiguous list that grows. It owns its elements and keeps its
allocator as an `AllocRef` (chapter 14): `ArrayList.new()` uses the system heap,
`ArrayList.using(a)` any allocator. Nothing is allocated until the first push.

- `push(v)` grows the block when full; allocation failure stops the program (`P0009`).
  `try_push(v)` returns the `AllocError` instead (the list is unchanged, `v` is dropped).
  `push_within_capacity(v)` never allocates: on a full list it stops the program.
- `reserve(n)` / `try_reserve(n)` make room for `n` more, so a loop of pushes after it allocates
  nothing. `pop()` gives the last element back, or `null`.
- `list[i]` / `list[i] = v` / `&mut list[i]` are bounds-checked (`P0006`). `list.as_slice()` /
  `list.as_mut_slice()` give a view of all of them, for any element type; `&list` and `&mut list`
  also coerce directly to `Slice<T>` and `SliceMut<T>` where a slice view is expected.
- A view or element borrow borrows the list, so a push while one lives is `E0202` (the push may
  move the block).
- Dropping the list drops each element once, first to last, then frees the block. A zero-sized
  `T` never allocates.

```agni run expect-exit=42
module arrays::lists;

import std::collection;
import std::collection::ArrayList;

fn total(s: Slice<i32>): i32 {
    var t: i32 = 0;
    var i: usize = 0;
    while (i < s.len()) {
        t = t + s[i];
        i = i + 1;
    }
    return t;
}

fn main(): i32 {
    var xs = ArrayList<i32>::new();
    xs.reserve(8);
    var i: i32 = 1;
    while (i <= 8) {
        xs.push(i);
        i = i + 1;
    }
    xs[0] = 10;
    let last = xs.pop() ?? 0;
    if (xs.len() != 7 || last != 8) {
        return 1;
    }
    return total(&xs) + 5;                  // `&ArrayList<T>` coerces to `Slice<T>`
}
```

## Changing the middle


- `insert(i, v)` shifts the elements from `i` on one place right (`i <= len()`); `try_insert`
  returns the `AllocError` instead of stopping the program.
- `remove(i)` gives the element at `i` back and shifts the rest left (order kept, O(len));
  `swap_remove(i)` moves the last element into the hole instead (O(1), order not kept). An index
  past the end stops the program (`P0009`).
- `truncate(n)` drops every element from `n` on, first to last; `clear()` drops them all. Both keep
  the capacity; `shrink_to_fit()` then gives the unused part back (an empty list frees its block).
- For `Copy` elements, `list.extend_from_slice(view)` appends a copy of a whole
  view with one copy (`try_extend_from_slice` too). `a == b` compares two lists element by element
  when the element type is `ops::Eq` (a list of such lists too).
- Sort through a mutable view. Use [iterators](11-arrays-views.md#loops-over-ranges-and-views)
  with `iter::map` and `iter::filter` to transform or select elements.

```agni run expect-exit=42
module arrays::edits;

import std::collection::ArrayList;

fn main(): i32 {
    var xs = ArrayList<i32>::new();
    let start: i32[4] = [1, 2, 4, 5];
    xs.extend_from_slice(&start);
    xs.insert(2, 3);
    let first = xs.remove(0);
    let moved = xs.swap_remove(0);
    xs.truncate(2);
    xs.shrink_to_fit();
    var want = ArrayList<i32>::new();
    want.push(5);
    want.push(3);
    if (xs != want || xs.capacity() != 2) {
        return 1;
    }
    return first + moved * 10 + 21;
}
```

## Elements that own things

The element type can be any type, owners included. The list moves a value in on `push` and hands it
back on `pop` / `remove`; indexing borrows. Dropping the list drops each element once, first to last,
and then frees the block, so a list of `String`s or a list of lists needs no cleanup code:

```agni run expect-exit=42
module collections::owners;

import std::collection::ArrayList;
import std::memory::AllocRef;
import std::memory::Heap;
import std::memory::testing::Counting;
import std::shared::Shared;
import std::sync::AtomicShared;
import std::string::String;

fn main(): i32 {
    let counting = AtomicShared::new(Counting::new(Heap {}));
    {
        var names = ArrayList<String>::using(AllocRef::shared(counting.clone()));
        names.push(String::from("alpha"));
        names.push(String::from("be"));
        names.push(String::from("gamma"));
        names[1].push('t');          // `list[i]` borrows the element mutably
        names[1].push('a');
        let last = names.pop() ?? String::new();   // moved out; the caller owns it now
        if (last != "gamma" || names.len() != 2 || names[1] != "beta") {
            return 1;
        }
        var grid = ArrayList<ArrayList<i32>>::new();
        var row = ArrayList<i32>::new();
        row.push(7);
        grid.push(move row);
        if (grid[0][0] != 7) {
            return 2;
        }
    }
    if (counting.get().live_blocks() != 0) {   // every block the strings used was freed
        return 3;
    }
    return 42;
}
```

## When allocation fails

`push`, `insert`, `reserve` and `extend_from_slice` allocate. When the allocator cannot give the block
the program stops with `P0009` "ArrayList: allocation failed". A program that has to survive that (a
server, a game with a memory budget) calls the `try_` twin: it returns `fails AllocError`, the list is
unchanged, and the value that did not fit is dropped.

`push_within_capacity(v)` never allocates: on a full list it stops the program, the way an assert would.
`reserve(n)` first, then pushes, is the way to know a loop cannot fail half way:

```agni run expect-exit=42
module collections::failing;

import std::collection::ArrayList;
import std::memory::AllocRef;
import std::memory::Heap;
import std::memory::testing::Failing;
import std::shared::Shared;
import std::sync::AtomicShared;

fn main(): i32 {
    // `Failing` makes allocation request 0 fail, like an out-of-memory machine.
    let broken = AtomicShared::new(Failing::new(Heap {}, 0));
    var xs = ArrayList<i32>::using(AllocRef::shared(broken.clone()));
    let failed = match xs.try_push(1) {
        ok() => false,
        err(e) => true,
    };
    if (!failed || xs.len() != 0) {
        return 1;
    }
    var ys = ArrayList<i32>::new();
    let reserved = match ys.try_reserve(4) {   // the heap does not fail here
        ok() => true,
        err(e) => false,
    };
    if (!reserved) {
        return 2;
    }
    ys.push_within_capacity(40);
    ys.push_within_capacity(2);
    return ys[0] + ys[1];
}
```

```agni run expect-panic="assertion failed: ArrayList: allocation failed (grown)"
module collections::oom;

import std::collection::ArrayList;
import std::memory::AllocRef;
import std::memory::Heap;
import std::memory::testing::Failing;
import std::shared::Shared;
import std::sync::AtomicShared;

fn main(): i32 {
    let broken = AtomicShared::new(Failing::new(Heap {}, 0));
    var xs = ArrayList<i32>::using(AllocRef::shared(broken.clone()));
    xs.push(1);
    return 0;
}
```

## Views, equality and conditional bounds

`list.as_slice()`, `list.as_mut_slice()`, and `list.extend_from_slice(view)` (`T: Copy`) are methods on `ArrayList<T>`. Conditional bounds restrict `extend_from_slice` and equality to element types that satisfy the required bound (`Copy` or `ops::Eq`):
Equality is a conditional conformance instead: `ArrayList<T: ops::Eq> impl ops::Eq;` says a list is
`ops::Eq` exactly when its element is, so `a == b` works on `ArrayList<i32>` and on a list of lists,
and an `ArrayList<P>` whose `P` has no `eq` is `E0414` where it is compared. Your own generic type
writes the same statement in its module, with a bounded member as the method:

```agni run expect-exit=42
module arrays::pairs;

import std::ops;

struct Pair<T> {
    a: T;
    b: T;
}

Pair<T: ops::Eq> impl ops::Eq;

fn Pair<T: ops::Eq>.eq(other: &Self): bool {
    return self.a == other.a && self.b == other.b;
}

fn main(): i32 {
    let p = Pair<i32> { a: 1, b: 2 };
    let q = Pair<i32> { a: 1, b: 2 };
    if (p != q) {
        return 1;
    }
    return 42;
}
```

The compiler checks the element bound even when the lists are empty.

```agni expect-error=E0414
module collections::missing_equality;

import std::collection::ArrayList;

struct Item { n: i32; }

fn main() {
    let a = ArrayList<Item>::new();
    let b = ArrayList<Item>::new();
    let same = a == b;
}
```

A view borrows the list (see the `E0202` rule above), so it must be gone before the next push or
insert. A view of owners (`Slice<String>`) follows the array element rules of chapter 11: an element is
borrowed, stored through a `SliceMut` (`view[i] = v` drops the old one) or taken with
`memory::replace(&mut view[i], v)`, never moved out:

```agni expect-error=E0206
module collections::no_move_out;

import std::collection::ArrayList;
import std::string::String;

fn main(): i32 {
    var names = ArrayList<String>::new();
    names.push(String::from("a"));
    let all = names.as_mut_slice();
    let first = move all[0];   // E0206: use memory::replace(&mut all[0], v)
    return first.len() as i32;
}
```

## Arenas: `Arena`

`std::memory::arena::Arena` hands out many small values that all die together. It takes an `AllocRef`, carves
values out of chunks (1024 bytes first, each new chunk twice the last; a value too big for the next chunk
gets a chunk of its own), and `reset()` drops every value at once while keeping the first chunk for the
next round. Dropping the arena gives every chunk back. `create(v)` takes the arena by `&` and returns
`&mut T` ([chapter 6](06-borrowing.md) has the borrow rules); `try_create(v)` returns `fails AllocError`
where `create` stops the program with `P0009` "Arena: allocation failed".

```agni run expect-exit=42
module collections::arena;

import std::memory::arena::Arena;
import std::memory::AllocRef;

struct Point { x: i32; y: i32; }

fn main(): i32 {
    var arena = Arena::new(AllocRef::heap());
    var round = 0;
    var total = 0;
    while (round < 3) {
        let a = arena.create(Point { x: 1, y: 2 });
        let b = arena.create(Point { x: 3, y: 4 });
        a.x += b.y;
        total = total + a.x + a.y + b.x;
        arena.reset();
        round = round + 1;
    }
    return total + 12;
}
```

The arena never runs destructors, so a type with one (or holding one, like `String`) is `E0102` at the
call; so is a linear type and an unbounded generic `T` (`T: Copy` is fine):

```agni expect-error=E0102
module collections::arena_owner;

import std::memory::arena::Arena;
import std::memory::AllocRef;
import std::string::String;

fn main(): i32 {
    let arena = Arena::new(AllocRef::heap());
    let name = arena.create(String::from("a"));   // E0102: String has a destructor
    return 0;
}
```

## Hashing: `std::hash`

`Map` and `Set` (R5.10b / c) find keys by hash. `std::hash` has the pieces: the `Hash` interface (a
value feeds its bytes into a hasher), the `Hasher` interface (`write` bytes, `finish` to a `u64`) and
`SipHash13`, keyed SipHash-1-3 like Rust's `HashMap` default. Fixed-width integers through
64 bits, `isize`, `usize`, `bool`, `char` and `StringView` implement `Hash`.
A struct implements it field by field. Keep it in step with `==`:
equal values must feed equal bytes. `hash::hash_one(k0, k1, &v)` hashes one value under a 128-bit key.

```agni run expect-exit=0
module collections::hashing;

import std::hash;
import std::hash::Hash;
import std::hash::SipHash13;

struct Point: Hash {
    x: i32;
    y: i32;
}

fn Point.hash(state: &mut SipHash13) {
    self.x.hash(state);
    self.y.hash(state);
}

fn main(): i32 {
    let a = Point { x: 3, y: -4 };
    let b = Point { x: 3, y: -4 };
    if (hash::hash_one(1, 2, &a) != hash::hash_one(1, 2, &b)) {
        return 1;
    }
    var state = SipHash13::with_keys(1, 2);   // streaming: any split of the same bytes agrees
    state.write_str("key");
    if (state.finish() == hash::hash_one(1, 2, &a)) {
        return 2;
    }
    return 0;
}
```

Hashing a `StringView` feeds the same data as `write_str`. For a byte view,
use `write` on the hasher. Splitting the bytes across calls gives the same
result as writing them in one call.

```agni run expect-exit=0
module collections::hash_views;

import std::hash;
import std::hash::SipHash13;
import std::string::StringView;

fn main(): i32 {
    let text: StringView = "key";
    var state = SipHash13::with_keys(1, 2);
    state.write_str(text);
    if (state.finish() != hash::hash_one(1, 2, &text)) { return 1; }
    var raw = SipHash13::with_keys(1, 2);
    raw.write(text.bytes());
    var split = SipHash13::with_keys(1, 2);
    split.write("k".bytes());
    split.write("ey".bytes());
    if (raw.finish() != split.finish()) { return 2; }
    return 0;
}
```

**Not yet (E0414)** A byte view does not implement `Hash`.

```agni expect-error=E0414
module collections::byte_hash;

import std::hash;

fn digest(bytes: Slice<u8>): u64 {
    return hash::hash_one(1, 2, &bytes);
}
```

**Not yet (E0414)** `u128` does not implement `Hash`.

```agni expect-error=E0414
module collections::unsigned_wide_hash;

import std::hash;

fn digest(value: u128): u64 {
    return hash::hash_one(1, 2, &value);
}
```

**Not yet (E0414)** `i128` does not implement `Hash`.

```agni expect-error=E0414
module collections::signed_wide_hash;

import std::hash;

fn digest(value: i128): u64 {
    return hash::hash_one(1, 2, &value);
}
```

**Not yet (E0901)** Interface methods cannot declare their own type
parameters. The `Hash.hash` method takes a concrete `&mut SipHash13`.

```agni expect-error=E0901
module collections::generic_method;

import std::hash::Hasher;

interface Digest {
    fn hash<H: Hasher>(state: &mut H);
}
```

## Hash maps: `Map`

`Map<K, V>` maps keys to values by hash (Rust `HashMap`, C# `Dictionary`). The key type implements
`Hash` and `ops::Eq`. For example, `char` implements both. `insert` returns the
old value (`V?`), `get` / `get_mut` return `null` for a missing key, `get_or_insert` is the "add or
update" entry point, and `for (kv in map)` walks the entries (`kv.key`, `kv.value`) in an unspecified
order; `keys()` / `values()` walk one side.

```agni run expect-exit=0
module collections::maps;

import std::collection::Map;

fn main(): i32 {
    var ages = Map<u32, i32>::new();
    let old = ages.insert(7, 30);       // null: 7 was new
    if (old != null) {
        return 1;
    }
    if ((ages.insert(7, 31) ?? 0) != 30) {   // the replaced value comes back
        return 2;
    }
    let key: u32 = 7;
    if let age = ages.get(&key) {
        if (*age != 31) {
            return 3;
        }
    }
    var counts = Map<u8, i32>::new();
    for (c in "hello".bytes()) {
        *counts.get_or_insert(*c, 0) += 1;   // count each byte
    }
    var total = 0;
    for (kv in counts) {
        total += kv.value;
    }
    let l: u8 = b'l';
    if (total != 5 || counts.len() != 4) {
        return 4;
    }
    let gone = counts.remove(&l);
    if (counts.contains_key(&l)) {
        return 5;
    }
    return 0;
}
```

Like `ArrayList`, growth is visible: `insert` / `get_or_insert` / `reserve` stop the program when the
allocator fails, `try_insert` / `try_reserve` return the `AllocError` and leave the map unchanged.
Both `Map` and `OrderedMap` return the displaced value from `insert` and `try_insert`.
The result of `try_insert(k, v)` is `V? fails AllocError`. A new key returns null.
Replacing a key keeps the stored key and transfers the old value to the caller.
For an optional value, unwrap the outer optional first. A present outer optional
can contain a stored null. Failed allocation drops the supplied key and value.
Holding a `get` result or looping over the map while inserting is a borrow error (E0202).
`Map.new()` uses a random SipHash key drawn from the operating system
and shared by default maps in the same process. `Map<K, V>.with_seed(k0, k1)`
sets the key explicitly, for example to reproduce a test.

```agni run expect-exit=42
module collections::character_key;

import std::collection::Map;

fn main(): i32 {
    var m = Map<char, i32>::new();
    let c: char = 'x';
    let old = m.insert(c, 42);
    if let n = m.get(&c) { return *n; }
    return 1;
}
```

`entry(key)` probes once and remembers the slot: `or_insert` / `or_insert_with` add the value only
when the key is missing, `and_modify` changes a stored value, `insert` / `remove` replace or take it
(Rust's entry API). An entry's `&mut V` result borrows the entry: to keep it past one statement,
name the entry (`var e = m.entry(k); let v = e.or_insert(0);`). `retain` keeps the entries a function accepts, and `values_mut()` /
`iter_mut()` write values in place. For string-keyed maps (`K: Text + FromStrKey`),
`get_or_insert_str(key, value)` / `get_or_insert_str_with(key, make)` (and fallible
`try_get_or_insert_str*`) probe with a `StringView` first and allocate an owned key only on a miss.

```agni run expect-exit=0
module collections::map_entries;

import std::collection::Map;

fn main(): i32 {
    var counts = Map<u8, i32>::new();
    for (c in "banana".bytes()) {
        *counts.entry(*c).or_insert(0) += 1;
    }
    var a = counts.entry(b'a');
    a.and_modify(fn(n: &mut i32) { *n *= 10; });   // only runs when 'a' is stored
    if (*a.or_insert(0) != 30) {
        return 1;
    }
    counts.retain(fn(c: &u8, n: &mut i32): bool => *n > 1);   // drops 'b'
    var vs = counts.values_mut();
    for (n in move vs) {
        *n += 1;
    }
    let n: u8 = b'n';
    if (counts.len() != 2) {
        return 2;
    }
    if let got = counts.get(&n) {
        if (*got != 3) {
            return 3;
        }
    }
    return 0;
}
```

The loop over `values_mut()` names the iterator and moves it in (`for (n in move vs)`).

**Not yet (E0102)** You cannot chain `or_insert` after `and_modify`.
The latter returns `void`. Name the entry and call each method on it.

```agni expect-error=E0102
module collections::entry_chain;

import std::collection::Map;

fn main() {
    var counts = Map<u8, i32>::new();
    counts.entry(1).and_modify(fn(n: &mut i32) { *n += 1; }).or_insert(0);
}
```

`drain()` takes every entry out as an owned `KeyValue` and leaves the map empty (even when the loop
stops early; the table stays allocated for reuse). `extend(other)` moves another map's entries in, the
incoming value winning for a key both hold; `try_extend` reserves room first, so on failure the map is
unchanged. `Set` has the same three.

```agni run expect-exit=0
module collections::map_drain;

import std::collection::Map;

fn main(): i32 {
    var stock = Map<u32, u32>::new();
    let a = stock.insert(1, 10);
    let b = stock.insert(2, 20);
    var delivery = Map<u32, u32>::new();
    let c = delivery.insert(2, 25);   // replaces 20
    let d = delivery.insert(3, 30);
    stock.extend(move delivery);
    var total: u32 = 0;
    var out = stock.drain();
    for (kv in move out) {            // kv: KeyValue<u32, u32>, owned
        total += kv.value;
    }
    if (total != 65 || !stock.is_empty()) {
        return 1;
    }
    return 0;
}
```

A `for` over `drain()` names the drain and moves it in, like `values_mut()`.
Map and set `extend` methods consume another map or set of the same type.
To use a different iterator, loop over it and insert each entry.

**Not yet (E0003)** An `Iterator` bound cannot specify an associated type
with `Item = X`.

```agni expect-error=E0003
module collections::item_constraint;

import std::iter::Iterator;

fn sum<I: Iterator<Item = i32>>(items: I) {}
```

## Hash sets: `Set`

`Set<T>` holds each value once (Rust `HashSet`, C# `HashSet`). It is a `Map<T, ..>` underneath, so the
value type needs `Hash` and `ops::Eq`, and hashing, growth and allocator rules are the map's. `insert`
returns `true` when the value was new (a duplicate is dropped), `remove` returns `true` when it was
there, `take` hands the stored value back and `get` borrows it. `for (v in set)` yields `&T`;
`is_subset` / `is_superset` / `is_disjoint` compare two sets, and `intersection` / `difference` walk
the values of one set that are (or are not) in another, borrowing both.

```agni run expect-exit=0
module collections::sets;

import std::collection::Set;

fn main(): i32 {
    var seen = Set<u8>::new();
    var repeats = 0;
    for (c in "mississippi".bytes()) {
        if (!seen.insert(*c)) {   // false: already in the set
            repeats += 1;
        }
    }
    if (seen.len() != 4 || repeats != 7) {
        return 1;
    }
    var vowels = Set<u8>::new();
    for (c in "aeiou".bytes()) {
        let fresh = vowels.insert(*c);
    }
    var shared = 0;
    for (c in seen.intersection(&vowels)) {   // i
        shared += 1;
    }
    var others = 0;
    for (c in seen.difference(&vowels)) {     // m, s, p
        others += 1;
    }
    if (shared != 1 || others != 3 || seen.is_subset(&vowels)) {
        return 2;
    }
    let s: u8 = b's';
    if (!seen.remove(&s) || seen.contains(&s)) {
        return 3;
    }
    return 0;
}
```

`try_insert(v): bool fails AllocError` / `try_reserve` are the fallible forms (the set is unchanged on
failure).

`ArrayList<T>`, `Map<K, V>`, `OrderedMap<K, V>`, and `Set<T>` implement `std::ops::Clone` when
their elements/keys/values implement `Clone`. Alongside the lazy borrowing iterators
`union` / `intersection` / `difference`, `Set<T: ops::Clone>` provides `union_set(&other)`,
`intersection_set(&other)`, and `difference_set(&other)` returning newly allocated owned sets.

```agni run expect-exit=0
module collections::clone_sets_and_str_insert;

import std::collection::Map;
import std::collection::Set;
import std::ops::Clone;
import std::string::String;

fn main(): i32 {
    var counts = Map<String, i32>::new();
    *counts.get_or_insert_str("hits", 0) += 2;
    *counts.get_or_insert_str("hits", 99) += 1;
    let total = counts.get_str("hits");
    if let got = total {
        if (*got != 3) {
            return 1;
        }
    } else {
        return 1;
    }

    var a = Set<String>::new();
    discard a.insert(String::from("alpha"));
    discard a.insert(String::from("beta"));
    var b = Set<String>::new();
    discard b.insert(String::from("beta"));
    discard b.insert(String::from("gamma"));

    let u = a.union_set(&b);
    let i = a.intersection_set(&b);
    let d = a.difference_set(&b);
    let cloned = d.clone();
    if (u.len() != 3 || i.len() != 1 || cloned.len() != 1) {
        return 2;
    }
    return 0;
}
```

## Counter-Intuitive Behavior & Watch-Outs

- **Holding an element borrow or slice view across `push` / `insert` / `remove` is `E0202`**: Because growing an `ArrayList` or `Map` may reallocate and move its buffer, any live `&list[0]`, `&map.get(&k)`, `list.as_slice()`, or `for (kv in map)` borrow blocks mutating methods until the last use of the borrow.
- **Derived `Hash` works with `impl Hash`, and must agree with `Eq`**: Structs and enums whose fields or payloads implement `Hash` can write `struct Key impl Hash, Eq { ... }` without writing `fn Key.hash` manually. If you write a custom `fn Key.eq` (for example, case-insensitive comparison), you must also write a matching `fn Key.hash` so equal keys always feed identical bytes (`hash(a) == hash(b)` whenever `a == b`).
- **String-keyed `Map<String, V>` lookup without allocating a `String`**: Use `get_str("literal")`, `get_mut_str("literal")`, `get_or_insert_str("literal", default)` (or `try_get_or_insert_str`) to probe with a `StringView` first—`String` and `StringView` feed identical bytes to `SipHash13` (`write_str`), so an owned `String` key is allocated only on a cache miss.
- **Moving an owned element out of `list[i]` or `SliceMut<T>` is `E0206`**: Writing `let x = move list[0];` fails because indexing cannot leave an uninitialized hole in a slice or list. Use `list.pop()`, `list.remove(0)`, `list.swap_remove(0)`, or `memory::replace(&mut list[i], replacement)`.
- **`for (kv in move drain_iter)` moves iterators like `drain()` and `values_mut()`**: Unlike `for (kv in map)` (which borrows `map` directly), `drain()` and `values_mut()` return an iterator value that must be moved into the loop (`move out`).
- **`Map` vs `OrderedMap` iteration item shapes**: `for (kv in map)` yields `KeyValue` (`kv.key`, `kv.value`), whereas `OrderedMap` (`iter()`, `range()`) yields tuple pairs `(&K, &V)` (`kv.0`, `kv.1`).

Holding a reference to an `ArrayList` element across `push` fails with `E0202`:

```agni expect-error=E0202
module collections::borrow_across_push;

import std::collection::ArrayList;

fn main(): i32 {
    var xs = ArrayList<i32>::new();
    xs.push(10);
    let first = &xs[0];
    xs.push(20);
    return *first;
}
```

Derived `Hash` and `Eq` work together automatically on composite keys (`impl ops::Eq, hash::Hash`), and `OrderedMap` keeps keys sorted by `ops::Order`:

```agni run expect-exit=0
module collections::derived_hash_and_ordered;

import std::collection::{Map, OrderedMap, Bound};
import std::hash::Hash;
import std::ops::{Eq, Order};

struct Cell: Eq, Order, Hash {
    x: i32;
    y: i32;
}

fn main(): i32 {
    var grid = Map<Cell, i32>::with_seed(1, 2);
    let c = Cell { x: 2, y: 5 };
    discard grid.insert(c, 42);
    if let v = grid.get(&c) {
        if (*v != 42) { return 1; }
    } else {
        return 2;
    }

    var sorted = OrderedMap<Cell, i32>::new();
    discard sorted.insert(Cell { x: 2, y: 0 }, 20);
    discard sorted.insert(Cell { x: 1, y: 9 }, 10);
    let hi = Cell { x: 2, y: 0 };
    var sum = 0;
    for (kv in sorted.range(Bound::unbounded, Bound::excluded { value: &hi })) {
        sum += *kv.1;
    }
    if (sum != 10) { return 3; }
    return 0;
}
```
