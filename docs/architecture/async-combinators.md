# Async combinators (L10.6a): join, join3, select, Either

> Status — implemented. Reviewed at `5659bcffc`.

Implementations live in [stdlib/std/task.agni](../../stdlib/std/task.agni) and satisfy [async.md](async.md) §2.4 without introducing runtime allocation or relaxing [language-decision-ledger.md](language-decision-ledger.md) `LD-036`.

## 1. Surface (`std::task`)

- `pub enum Either<A, B>` (`left { pub value: A }`, `right { pub value: B }`), with `&Self` predicates `is_left()` and `is_right()`.
- `pub ref struct Join<ref A: Operation, ref B: Operation> impl Operation` (`Output = (A.Output, B.Output)`) constructed by `pub fn join(a: A, b: B): Join<A, B> from a, b`.
- `pub ref struct Join3<ref A: Operation, ref B: Operation, ref C: Operation> impl Operation` (`Output = (A.Output, B.Output, C.Output)`) constructed by `pub fn join3(a: A, b: B, c: C): Join3<A, B, C> from a, b, c`.
- `pub ref struct Select<ref A: Operation, ref B: Operation> impl Operation` (`Output = Either<A.Output, B.Output>`) constructed by `pub fn select(a: A, b: B): Select<A, B> from a, b`.

Design properties:
- **Zero allocation & inline composition:** `Join`, `Join3`, and `Select` are `ref struct` operations stored inline in the caller or parent `async fn` frame.
- **No `Transfer` bound:** Combinators run all child operations on the polling task's executor, so `@task::local` and non-`Transfer` captures (`Shared<T>`) compose naturally.
- **Borrow-safe siblings:** `from a, b` lets child operations borrow disjoint caller/parent parameters (e.g. `async fn(&u32)` awaited inside `async fn`), while conflicting `&mut` aliases across siblings are rejected at compile time (`E0202`).
- **Value-typed outputs:** Branch outputs are stored in `Option<Output>` / tuples / `Either`, requiring value-typed (non-`void`) operation outputs.

## 2. Polling Fairness, Cancellation & Drop Invariants

- **Rotating poll order:** Each combinator maintains `turn: u8` and advances `turn = (start + 1) % N` on every `poll`. Polling steps `(start + 0) % N .. (start + N - 1) % N`, preventing starvation when one branch is constantly ready or busy-waking while peers still need polling.
- **No repoll of completed children (`Join` / `Join3`):** When branch `k` returns `Poll.ready { value }`, its output is moved immediately into `out_k` and its operation slot `k` is cleared to `null` (dropping that child before any subsequent poll). While sibling branches remain `.pending`, completed slots stay `null` and are never polled again.
- **Immediate loser cancellation (`Select`):** When the winning branch returns `Poll.ready { value }`, `Select.poll` sets `self.done = true` and clears both `self.a = null` and `self.b = null`, dropping both the winner and losing branch before returning `Either.left` / `Either.right`.
- **Completion guard & mid-flight drop:** Every `poll` asserts `!self.done` so completed combinators cannot be repolled. Dropping an incomplete `Join`, `Join3`, or `Select` drops every remaining live child slot and stored output exactly once.

## 3. LD-036 Restriction (Repeated Borrowed `select`)

Per [language-decision-ledger.md](language-decision-ledger.md) `LD-036`, `select` accepts owned `Operation` values only. There is no `&mut Operation` overload for repeatedly polling borrowed futures across iterations; attempting `task::select(&mut op_a, &mut op_b)` is rejected at compile time (`E0414`).

## 4. Verification

- [tests/test_l10_6a_combinators.py](../../tests/test_l10_6a_combinators.py): covers completion orders, non-Copy / single-drop traces, mid-flight cancellation drop, loser cancellation trace, no-repoll assertion, constantly ready peer fairness, `@task::local` / `Shared<u32>`, param-borrowing children, and compile-fail guards (`E0414` for repeated borrowed `select`, `E0202` for `&mut` sibling aliasing).
- `scripts/gen_std_index.py --check`, `scripts/check_doc_links.py`, and `scripts/check_rationale.py`.
