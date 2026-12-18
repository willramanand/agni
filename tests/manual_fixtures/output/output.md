# Doc-test fixture: expect-output against a stub compiler

```agni run expect-output
module fixture::hello;

fn main() {
}
```

```output
hello
world
```

```agni run expect-output
module fixture::wrong;

fn main() {
}
```

```output
not hello
```
