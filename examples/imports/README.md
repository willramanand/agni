# Explicit import fixtures

Build from the repository root with the Agni executable on your path.

```text
agni build examples/imports/main.agni -o imports-demo
```

The executable exits with 42. These local, non-generic `Array` and `String` declarations are scalar-backed import fixtures, not standard-library containers or text implementations. They demonstrate the planned public paths without claiming those library APIs exist. The `kit` tree is local: a local tree named `std` is rejected (E0116), since `std` is the shipped standard library. The compiler loads only these local fixture modules; no dependencies are fetched.
