# 10. Slices and Collections

Programs rarely work with just one value at a time. You'll constantly hold lists of numbers, lookup
tables of names and scores, and pieces of text.

Agni gives you distinct, honest types for each job so you always know whether data lives on the
stack, on the heap, or is just a borrowed view.

## Fixed-size arrays `T[N]`

When you know the exact count at compile time, a fixed-size array **`T[N]`** stores elements right
inline (no heap allocation):

- Literal with values: `[10, 20, 30]`
- Repeat initializer: `[0; 4]` (four zeros)
- Bounds-checked indexing: `nums[0]` (panics `P0006` if out of range)

## Views: `Slice<T>` and `SliceMut<T>`

You don't want a function like `sum` to only accept `i32[3]`, or to copy an entire list just to read
it. A **slice** is a tiny borrowed window (pointer + length) into contiguous elements — whether they
come from a fixed array, a sub-range, or a growable `ArrayList<T>`:

- `Slice<T>` — read-only view (`&arr`, `arr[1..3]`, `&list`)
- `SliceMut<T>` — mutable view (`&mut arr`, `&mut arr[0..2]`, `&mut list`)

```agni run expect-output
module tour::arrays_slices;

import std::io;

fn sum(items: Slice<i32>): i32 {
    var total = 0;
    for (x in items) {
        total += *x;
    }
    return total;
}

fn double_all(items: SliceMut<i32>) {
    for (x in items) {
        *x *= 2;
    }
}

fn main() fails io::IoError {
    var nums: i32[4] = [1, 2, 3, 4];
    double_all(&mut nums[1..3]);
    let all = sum(&nums);
    try io::println($"nums=[{nums[0]}, {nums[1]}, {nums[2]}, {nums[3]}] sum={all}");
    return ok();
}
```

```output
nums=[1, 4, 6, 4] sum=15
```

Notice `for (x in items)` borrows each element, so `*x` reads (or writes, on `SliceMut<T>`) the
element value directly.

## Growable lists: `ArrayList<T>`

When you don't know how many items you'll have ahead of time, use **`std::collection::ArrayList<T>`**.
It grows on demand, owns its elements, and frees its memory automatically when it goes out of scope.

```agni run expect-output
module tour::array_list;

import std::collection::ArrayList;
import std::io;

fn main() fails io::IoError {
    var scores = ArrayList<i32>::new();
    scores.push(10);
    scores.push(20);
    scores.push(12);

    let last = scores.pop() ?? 0;
    var sum = last;
    for (s in scores) {
        sum += *s;
    }
    try io::println($"len={scores.len()} last={last} sum={sum}");
    return ok();
}
```

```output
len=2 last=12 sum=42
```

Tip: `push` stops the program on out-of-memory (`P0009`), while `try_push` returns `fails AllocError`
if you want to handle allocation failure explicitly.

## Hash maps: `Map<K, V>`

Agni's hash map lives at **`std::collection::Map<K, V>`** (analogous to `HashMap` in Rust or `dict`
in Python). Keys must be hashable and comparable (`K: hash::Hash + ops::Eq`).

- `map.insert(key, value)` stores or updates an entry.
- `map.get(&key)` returns `&V?` (a borrowed optional — `null` if absent).
- `map.get_str("alice")` looks up string keys without allocating a temporary `String`!

```agni run expect-output
module tour::hash_map;

import std::collection::Map;
import std::io;
import std::string::String;

fn main() fails io::IoError {
    var ages = Map<String, i32>::new();
    ages.insert(String::from("alice"), 30);
    ages.insert(String::from("bob"), 25);

    if let alice_age = ages.get_str("alice") {
        try io::println($"alice={*alice_age}");
    }
    let missing = ages.get_str("carol") == null;
    try io::println($"carol missing={missing} count={ages.len()}");
    return ok();
}
```

```output
alice=30
carol missing=true count=2
```

## Text: `String` vs `StringView`

Agni keeps owned and borrowed text distinct — both are guaranteed valid UTF-8:

| Type | Ownership | Typical use |
|---|---|---|
| **`StringView`** | Borrowed, read-only (zero allocation) | String literals `"hi"`, function parameters, slices `&s[0..2]` |
| **`String`** (`std::string::String`) | Owned, growable heap buffer | Building text, reading lines from input, storing owned fields |

```agni run expect-output
module tour::strings;

import std::io;
import std::string::String;
import std::string::StringView;

fn greet(name: StringView) fails io::IoError {
    try io::println($"Hello, {name}!");
    return ok();
}

fn main() fails io::IoError {
    var built = String::from("Agni");
    built.push_str(" Tour");
    try greet(built.view());
    try greet("world");
    try io::println($"bytes={built.len()}");
    return ok();
}
```

```output
Hello, Agni Tour!
Hello, world!
bytes=9
```

Default to accepting `StringView` in function parameters whenever you only need to *read* text —
then callers can pass literals, slices, or `built.view()` with zero copying!

## Key takeaways

- Use `T[N]` for fixed-size inline arrays; `Slice<T>` / `SliceMut<T>` for borrowed views.
- Use `ArrayList<T>` for growable lists (`&list` coerces directly to `Slice<T>`).
- Use `Map<K, V>` (`std::collection::Map`) as Agni's hash map; `get_str` avoids allocating keys.
- Use `StringView` for read-only borrowed text and `String` for owned growable UTF-8 text.
- Borrow checking stops you from modifying a list while a slice or loop borrow into it is still live.

## Try it

1. Create an `ArrayList<i32>`, push five numbers, and pass `&list` to a `fn max(items: Slice<i32>): i32?`.
2. Use a `Map<String, i32>` to track scores for two players and look them up with `get_str`.
3. Write a function taking `StringView` and call it with both a literal `"abc"` and `s.view()`.

## Go deeper

- [Manual Ch. 11: Arrays, views, and `params` variadics](../manual/11-arrays-views.md)
- [Manual Ch. 19: Collections (`ArrayList`, `Map`, `Set`, `Arena`)](../manual/19-collections.md)
- [Manual Ch. 3: Text (`String` and `StringView`)](../manual/03-types.md#owned-text-string)
