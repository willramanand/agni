# Agni Examples

Concise, single-feature samples grouped by topic. Run any sample with `agni run <path>`.

## Basics

| Sample | Description |
| --- | --- |
| [basics/hello.agni](basics/hello.agni) | Hello World using `std::io::println`. |
| [basics/variables.agni](basics/variables.agni) | `let`, `var`, `const`, and shadowing. |
| [basics/types_casts.agni](basics/types_casts.agni) | Scalars, checked arithmetic, wrapping `+%`, and `as` casts. |
| [basics/control_flow.agni](basics/control_flow.agni) | `if` expressions, `for`, `while`, and `match`. |
| [basics/functions.agni](basics/functions.agni) | Defaults, recursion, and variadic `params` slices. |
| [basics/formatting.agni](basics/formatting.agni) | `$"..."` interpolation and format specifiers. |

## Data

| Sample | Description |
| --- | --- |
| [data/structs_methods.agni](data/structs_methods.agni) | Struct defaults, contextual `{ .. }`, constructors, and methods. |
| [data/enums_match.agni](data/enums_match.agni) | Unit and payload enums with exhaustive `match`. |
| [data/optionals.agni](data/optionals.agni) | `T?`, `null`, `if let`, and `??`. |
| [data/arrays_slices.agni](data/arrays_slices.agni) | `T[N]`, `Slice<T>`, `SliceMut<T>`, and subslicing. |
| [data/collections.agni](data/collections.agni) | Dynamic `ArrayList<T>` and `Map<K, V>`. |

## Errors

| Sample | Description |
| --- | --- |
| [errors/fails_try.agni](errors/fails_try.agni) | `fails E`, `ok()`, `err()`, `try`, and `match`. |
| [errors/error_wrapping.agni](errors/error_wrapping.agni) | Automatic `try` conversion with `wraps`. |
| [errors/result_methods.agni](errors/result_methods.agni) | `Result` combinators (`map`, `map_err`, `unwrap_or`). |

## Memory

| Sample | Description |
| --- | --- |
| [memory/ownership_move.agni](memory/ownership_move.agni) | `own T`, `new`, explicit `move`, and automatic drop. |
| [memory/borrowing_from.agni](memory/borrowing_from.agni) | `&T`, `&mut T`, and returned borrows with `from`. |
| [memory/ref_struct.agni](memory/ref_struct.agni) | Non-owning borrowed view in a `ref struct`. |
| [memory/defer_drop.agni](memory/defer_drop.agni) | LIFO `defer` cleanup and custom `drop fn`. |
| [memory/linear_types.agni](memory/linear_types.agni) | Must-consume `linear struct`. |
| [memory/interior_mut.agni](memory/interior_mut.agni) | Interior mutability with `Cell<T>`. |

## Abstractions

| Sample | Description |
| --- | --- |
| [abstractions/generics.agni](abstractions/generics.agni) | Generic structs and functions. |
| [abstractions/interfaces.agni](abstractions/interfaces.agni) | `interface`, conformances, and bounded generics. |
| [abstractions/closures.agni](abstractions/closures.agni) | Capturing closures with `Fn` and `FnMut` bounds. |
| [abstractions/operators.agni](abstractions/operators.agni) | Operator overloading with `std::ops::Add` and `Eq`. |
| [abstractions/annotations.agni](abstractions/annotations.agni) | User annotations and `const for` inspection. |

## Systems

| Sample | Description |
| --- | --- |
| [systems/files_io.agni](systems/files_io.agni) | Writing, reading, and removing files with `std::fs`. |
| [systems/threads.agni](systems/threads.agni) | Spawning and joining an OS thread with `[move]` capture. |
| [systems/atomics.agni](systems/atomics.agni) | Lock-free `Atomic<T>` `fetch_add` and `load`. |
| [systems/async_await.agni](systems/async_await.agni) | Concise `async fn`, `await`, and `task::block_on`. |
| [systems/simd.agni](systems/simd.agni) | Portable `Simd<f32, 4>` vector math and reduction. |
| [systems/c_interop.agni](systems/c_interop.agni) | Calling libc via `extern C` and `c struct`. |

## Multi-file & Project Structure

| Directory | Description |
| --- | --- |
| [modules/](modules/) | Minimal multi-file module layout. |
| [imports/](imports/) | Importing across sibling and nested modules. |
| [packages/](packages/) | Workspace packages with `agni.toml` and `agni.lock`. |
| [hot_reload/](hot_reload/) | Dynamic guest/host hot-reload example. |
