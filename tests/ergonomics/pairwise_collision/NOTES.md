# pairwise_collision: `a[i]` / `a[j]` both mutable in one array

- Natural: no (direct `&mut bodies[i]` + `&mut bodies[j]` cannot be proved disjoint statically).
- Workarounds: 0 std split (`crux.agni` uses `SliceMut.get_two_mut` from GE.1, replacing the copy-out workaround so non-Copy structs work cleanly too).
- unsafe: no. Lines natural / crux / rust / c: 25 / 31 / 18 / 14.
- Rust: same error (E0499); Rust's idiomatic std fix is `split_at_mut` / `get_disjoint_mut`, matching Agni's `SliceMut.get_two_mut`.
- Fix row: GE.1 (`SliceMut.get_two_mut` / `split_at_mut`) landed; `natural.agni` stays `E0202` as intended by spec section 6 (dynamic index overlap).

natural-fails: E0202

```
natural.agni:24:42: error E0202: access conflicts with exclusive loan at 24:21
natural.agni:24:21: note: exclusive loan taken here
```

Spec section 6: dynamic indices overlap unless a checked library operation splits them (`SliceMut.get_two_mut`).
