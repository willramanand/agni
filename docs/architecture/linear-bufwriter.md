# Linear BufWriter (LD-035): recoverable finish and explicit abort

> Status — implemented. Reviewed at `ede8f7fd7`.

Design note for `LD-035` ([language-decision-ledger.md](language-decision-ledger.md),
[language-simplification-design.md](language-simplification-design.md) §D4.6) implemented in
[stdlib/std/io/buffered.agni](../../stdlib/std/io/buffered.agni) and re-exported from
[stdlib/std/io.agni](../../stdlib/std/io.agni).

## 1. Problem

Previously `BufWriter<W>` attempted a best-effort flush inside `drop fn BufWriter` and discarded
any flush `Error`. Because drop swallows errors, callers could silently lose buffered trailing
bytes on scope exit, and `into_inner()` dropped the writer and remaining buffer on flush failure.

## 2. Linear Completion API (`std::io`)

- `pub linear struct BufWriter<W: Write> impl Write, Flush` replaces the old flushing destructor
  with a rollback-only `drop fn BufWriter` (`self.held.clear()`). Normal control-flow exits must
  consume the writer (`E0208` if left unconsumed on a normal return), while error cleanup and
  async `await` cancellation can safely drop the writer without writing.
- `pub linear struct BufFinishError<W: Write>` carries `{ pub error: Error, pub writer: BufWriter<W> }`,
  with convenience methods `into_writer(self): BufWriter<W>`, `abort(self): Error`, and a matching
  rollback-only `drop fn BufFinishError` (`self.writer.held.clear()`) so async cancellation while
  holding `BufFinishError` across `await` drops cleanly without retrying writes.
- `pub fn BufWriter.finish(self: Self): W fails BufFinishError<W>`: flushes buffered bytes to `W`
  and returns `inner` on success. On partial write + failure, `flush()` discards only the accepted
  prefix (`discard_written(done)`) and `finish` returns `err(BufFinishError { error, writer })` with
  the exact unwritten tail intact for caller-directed retry or abandonment.
- `pub fn BufWriter.abort(self: Self): W`: discards buffered unwritten bytes and returns `inner`
  without flushing or retrying any writes.
- `pub fn BufWriter.into_inner(self: Self): W fails BufFinishError<W>`: delegates to `finish()` so
  no consuming path silently discards buffered data on flush failure.

## 3. Error Cleanup, Cancellation, and Durability

- **No implicit retry:** Error unwinding (`try` / `err`), async task cancellation (dropping a
  suspended operation frame), and `abort()` drop `BufWriter` fields directly (`held` and `inner`)
  without invoking `W.write` or retrying a failed flush.
- **Durability stays separate:** `finish()` guarantees buffered bytes were accepted by `W` (e.g.
  `File` / OS write calls) and returns `W`. Storage durability (`sync_all` / `fsync`) remains an
  explicit operation on the returned `W` (`let file = try (move bw).finish(); ...`).

## 4. Breaking Change Summary (for L11)

- `BufWriter<W>` is `linear`: ordinary exit paths must call `(move bw).finish()`, `(move bw).into_inner()`,
  or `(move bw).abort()` instead of relying on implicit flush-on-drop (`E0208`).
- `BufWriter.into_inner` now fails with `BufFinishError<W>` instead of bare `io::Error`.

## 5. Verification

- [tests/test_ld035_bufwriter.py](../../tests/integration/test_borrow_and_ownership.py): short writes + flush
  failures with exact tail retry, zero duplicate/lost bytes, error cleanup / cancellation / `abort`
  zero-retry assertions, `BufFinishError` helpers, and compile-fail `E0208` check for unconsumed
  `BufWriter`.
- `std-index`, `doc-examples-std`, updated [20-io.md](../manual/20-io.md) manual test, and updated
  `BufWriter` conformance blocks in [tests/test_compiler.py](../../tests/test_compiler.py).
