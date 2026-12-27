# Derived contract cards and convention checks (L5.4 / LD-040)

> Status — implemented. Reviewed at `3e69efd0f`.

Implements **L5.4** ([roadmap](language-simplification-roadmap.md#8-phase-5--standard-library-consolidation),
[language-simplification-design.md](language-simplification-design.md#d5-standard-library-consolidation),
[LD-040](language-decision-ledger.md#user-decisions-on-2026-12-12)) across `src/doc/*`,
`src/lsp/features_navigation.cpp`, and `src/cli/doc_command.cc`.

## 1. Derived contract cards (`alloc`, `panics`, `blocks`, `thread`)

Every function and method carries a derived `ContractCard` (`src/doc/model.hpp`, `src/doc/model.cpp`)
computed directly from the checked AST and transitive call graph in `Program` (never from hand tags):

- **`alloc`** (`"no" | "may" | "yes"`): tracks `Expr::New` (`new T`), allocator builtins and externs
  (`crux_allocate`, `memory::core::{alloc, realloc}`, `AllocRef::{alloc, realloc}`, `Allocator`,
  `malloc`/`calloc`/`realloc`), indirect function pointers, and transitive callees. Distinguishes
  unconditional allocation paths (`"yes"`) from branch/loop/dynamic paths (`"may"`) and
  zero-allocation paths (`"no"`, e.g. `ArrayList.new()`, `String.new()`).
- **`panics`** (`"no" | "may" | "yes"`): tracks `panic` / `unreachable` / `assert` / `crux_panic`,
  checked integer arithmetic (`+`, `-`, `*`, `/`, `%`, `<<`, `>>`, compound assignments — excluding
  wrapping `+%`, `-%`, `*%`, float ops, and proved safe constant divisors/shifts), signed unary
  `-`, lossy/narrowing `as` casts, slice/array indexing, dynamic/fn-ptr dispatch, and transitive
  callees.
- **`blocks`** (`"no" | "may" | "yes"`): tracks OS synchronization and blocking primitives
  (`std::thread::sleep`, `JoinHandle.join`, `Mutex.lock`, `RwLock.{read, write}`, `Condvar.wait`,
  `Channel.{send, recv}`, `Once.call_once`, `task::block_on*`, `std::os::wait::*`, blocking OS
  externs, and `Read`/`Write`/`Flush`/`Seek` interface calls) and transitive callees.
- **`thread`** (`"any" | "transfer" | "local"`): reflects `@task::local` / `@task::no_share`
  markers, settled `async_op` `Transfer`/`Share` traits, and signature parameter/return capability
  constraints.

Outputs:
- **Doc JSON** (`src/doc/json.cpp`): `"contract":{"alloc":...,"panics":...,"blocks":...,"thread":...}`
  on every `fn` and `method` item.
- **Doc HTML** (`src/doc/html.cpp`): `<div class="contract-card">` pills below each item's signature
  and badges.
- **LSP hover** (`src/lsp/features_navigation.cpp`): `Contract: ...` line in function/method
  `textDocument/hover` markdown.

## 2. Explicit allocation vs constructors (`--check-conventions`, `LD-040`)

- `new T { ... }` allocates explicitly on the global heap (`alloc="yes"`).
- `T.new()` and sibling constructors (`default`, `empty`, `create`, `make`, `build`, `init`, `from*`
  without an `AllocRef`/`Allocator` parameter or `_in` suffix) must not hide heap allocation
  (`contract.alloc != no`).
- `agni doc --check-conventions` (and `agni check --check-conventions` in `src/cli/doc_command.cc`
  calling `doc::check_conventions` in `src/doc/check.cpp`) flags hidden-allocation constructors
  with `[LD040]` and accepts allocation-free constructors (`ArrayList.new`, `String.new`, value
  `Point.new`) and explicit-allocator constructors (`using(alloc)` / `*_in(alloc)` / `new T`).

## 3. Verification

- [tests/test_l5_4_contract_cards.py](../../tests/integration/test_modules_and_stdlib.py): verifies 100%
  `pub fn` contract coverage in JSON and HTML, golden expectations for 10 representative `pub fn`s
  (both allocating and non-allocating constructors), LSP hover cards, and `--check-conventions`
  rejections vs clean passes.
- `doc-comment`, `doc-markdown`, `doc-site`, `lsp-0`, `diagnostic-registry`.
