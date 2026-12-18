# Doc-test fixture: every block drifted from the compiler

```agni run expect-exit=7
module drift::exit;

fn main(): i32 {
    return 42;
}
```

```agni expect-error=E0999
module drift::error;

fn main(): i32 {
    let a: i32 = true;
    return a;
}
```

```agni expect-error=E0102
module drift::fixed;

fn main(): i32 {
    return 0;
}
```

```agni run expect-panic="division by zero"
module drift::panic;

fn increment(value: u8): u8 {
    return value + 1;
}

fn main() {
    let value = increment(255);
}
```

```agni
module drift::broken;

fn main(): i32 {
    let a: i32 = true;
    return a;
}
```

```agni run bogus-attr
module drift::attr;

fn main() {
}
```
