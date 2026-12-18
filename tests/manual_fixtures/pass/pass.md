# Doc-test fixture: every supported attribute passes

## Blocks

```agni
module fixture::compile;

fn main(): i32 {
    return 0;
}
```

```agni compile
module fixture::explicit;

fn main() {
}
```

```agni run
module fixture::run;

fn main() {
}
```

```agni run expect-exit=42
module fixture::exit;

fn main(): i32 {
    return 42;
}
```

```agni expect-error=E0102
module fixture::error;

fn main(): i32 {
    let a: i32 = true;
    return a;
}
```

```agni run expect-panic="integer overflow"
module fixture::panic;

fn increment(value: u8): u8 {
    return value + 1;
}

fn main() {
    let value = increment(255);
}
```

```agni ignore
this is not valid Crux and is never run
```

## Multi-file group

```agni file=demo/math.agni
module demo::math;

pub const offset: i32 = 2;

pub fn twice(value: i32): i32 {
    return value * 2;
}
```

```agni run expect-exit=42 file=main.agni
module fixture::app;

import demo::math as numbers;

fn main(): i32 {
    return numbers::twice(20) + numbers::offset;
}
```
