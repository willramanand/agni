# Capability opt-outs and public promises (LC3, LC6)

> Status — proposed. Reviewed at `3005c8371`.

Design note for **LC3** and **LC6** ([roadmap](language-simplification-roadmap.md#4-phase-1--foundational-simplification),
[SC §2, §4](structural-capabilities.md), [LD-012](language-decision-ledger.md#proposed-details-and-remaining-recommendations),
[LD-041](language-decision-ledger.md#additional-user-decisions-on-2026-12-12)).
Implements negative markers, redundant `impl unsafe` hygiene, and explicit
opt-in public `Copy` / `Plain` promises once **LC1** capability settlement is
in place.

## Problem

### LC3 — Negative markers, phantom opt-outs, and redundant `impl unsafe`

1. **No negative marker (`impl not X`).** Because Clynx has no explicit opt-out
   statement, `stdlib/std` uses 8 phantom `(const u8*)?` fields to poison
   structural `Share` (and unintentionally poison `Transfer`, forcing extra
   `impl unsafe Transfer;` declarations):
   - `stdlib/std/sql/async_sql.cx`: `AsyncConnection.not_share` (`:1145`),
     `AsyncStatement.not_share` (`:2358`), `AsyncRows.not_share` (`:2939`),
     `AsyncRowRef.not_share` (`:3296`), `AsyncTx.not_share` (`:3403`),
     `AsyncSavepoint.not_share` (`:4079`), `AsyncPooledConn.not_share` (`:4216`).
   - `stdlib/std/task/reactor.cx`: `OsReactor.local_only` (`:125`).
2. **Redundant `impl unsafe X`.** Several std types assert `impl unsafe Share`,
   `Transfer`, or `ReloadSafe` even though structural derivation already proves
   the capability (verified in SC §1 / probe `p04`), e.g. `FixedBitSet`
   (`stdlib/std/collection/fixed_bit_set.cx:15,18,21`), `Handle<T>`
   (`stdlib/std/collection/store.cx:116,119,122`), `PgConnector`
   (`stdlib/std/sql/pg/conn.cx:6576,6578`), and `TdsConnector`
   (`stdlib/std/sql/tds/conn.cx:155,157`).
3. **Inaccurate `SAFETY` comment.** `MySqlConnector` (`stdlib/std/sql/mysql/conn.cx:659-662`)
   claims `MySqlConfig` contains only `String`, `Secret`, `Duration`,
   primitives, and `bool`, ignoring `compress_codec: CompressCodecBox?` (`:211`),
   which boxes a `MySqlCompressCodec + Transfer` without a `Share` bound
   (`stdlib/std/sql/mysql/packet.cx:408-418`).

### LC6 — Implicit public `Copy` and `Plain` leakage (LD-041)

Today `Copy` and `Plain` are silently derived and exported for `pub struct` /
`pub enum` declarations (`src/checker.cpp:35570-35643` and `plain_rule` at
`:1557-1757`). Adding a private `String` field or padding byte to a `pub` type
silently breaks downstream `T: Copy` or `T: Plain` callers without a declaration-site
contract violation. Under **LD-041**:

- Public `Copy` and `Plain` guarantees must be **explicitly opted in** (`P impl Copy;`,
  `P impl Plain;`, or conditional `Pair<T: Copy> impl Copy;`).
- Private types retain structural inference with no annotation noise.
- `impl unsafe Copy` and `impl unsafe Plain` remain forbidden (computable
  structural facts, never unsafe overrides).

## Approach

### Part A — LC3: `impl not X;` and redundant `impl unsafe` lint

1. **Syntax & AST (`src/parser.cpp:5748-5767`, `src/crux.hpp:2661`):**
   - Extend `ConformanceDecl` with `bool negated = false;`.
   - In `Parser::conformance_list`, allow `not` before the marker name
     (`T impl not Share;`, `T impl not Transfer;`, `T impl not ReloadSafe;`,
     `T impl not Copy;`, and inline list form `struct T impl not Share { ... }`).
   - Reject `impl unsafe not X` and `impl not unsafe X` (`E0003`) and reject
     negating ordinary interfaces (`impl not Eq`, `impl not Plain` if outside the
     permitted marker/Copy set) with `E0863` / `E0864`.
2. **Checking & capability integration (`src/checker.cpp:30610-30750`, `src/capability_graph.cpp`):**
   - `impl not X` requires **no** `///` `SAFETY` comment (restricting a
     capability is always safe) and requires the type's own module (`E0415`
     otherwise, matching `impl unsafe`).
   - Record opt-out flags + source `Span` on `Structure` / `Enumeration` and
     serialize them in `std_snapshot.cpp` and `interface_text` (`src/checker.cpp:35570`).
   - Reject contradictory assertions on the same type (`impl not Share` and
     `impl unsafe Share` → `E0418`).
   - When a bound `T: Share` / `T: Transfer` / `T: ReloadSafe` fails because of
     an opt-out, emit `E0863` (or `E0864` for `ReloadSafe`) naming the opt-out
     location (`"opted out at <file>:<line>:<col>"`) in `related[]` / `origin[]`.
3. **Redundant `impl unsafe X` lint (`src/lint.cpp`, `src/checker.cpp`):**
   - Evaluate the type's structural capability **ignoring** `impl unsafe X` (for
     generic declarations, evaluate with `T: Share` / `T: Transfer` / `T: ReloadSafe`
     matching the statement head's `marker_needs`).
   - If the structural verdict already grants `X` without the override, emit a
     diagnostic (error in `unit.shipped_std`, warning elsewhere, with a
     mechanical `fixes[]` removal edit for L11.2).
   - Ensure `FixedBitSet` (`fixed_bit_set.cx:15,18,21`) and `Handle<T>`
     (`store.cx:116,119,122`) trigger this lint and delete those redundant
     lines plus the redundant `PgConnector` / `TdsConnector` opt-ins if
     structural.
4. **Std cleanup & MySql SAFETY fix:**
   - Replace the 8 phantom `(const u8*)?` fields with `impl not Share;` (and
     `impl not Transfer;` on `OsReactor`; `AsyncPooledConn` keeps
     `impl unsafe Transfer;` for `pool_ptr: u8*` and adds `impl not Share;`).
     Delete now-unnecessary `impl unsafe Transfer;` only where remaining
     fields are structurally `Transfer` (`OsReactor` removes `not_share`/`local_only`
     and declares `impl not Share, not Transfer;`; `AsyncRows`, `AsyncTx`, and
     `AsyncSavepoint` hold `AtomicShared<Mutex<...>>` which IS structurally
     `Share + Transfer`, so all three MUST add `impl not Share;` and drop
     `impl unsafe Transfer;`; `AsyncConnection`, `AsyncStatement`, and
     `AsyncRowRef` hold `AtomicShared<AsyncConnBox>` where `AsyncConnBox` is
     `!Share`, so all three MUST declare `impl not Share;` explicitly and keep
     `impl unsafe Transfer;` unless `AsyncConnBox` is refactored).
     All 6 async SQL structs (`AsyncConnection`, `AsyncStatement`, `AsyncRows`,
     `AsyncRowRef`, `AsyncTx`, `AsyncSavepoint`) plus `AsyncPooledConn`
     explicitly declare `impl not Share;` so `!Share` never depends on
     accidental inner field traits.
   - Fix `MySqlConnector` (`stdlib/std/sql/mysql/conn.cx:659-662`) and
     `CompressCodecBox` (`stdlib/std/sql/mysql/packet.cx:415-418`): either
     require `MySqlCompressCodec + Share + Transfer` in `CompressCodecBox.new`
     (matching `WireConnector.new<C: WireConnect + Share + Transfer>`) and
     document `compress_codec` in `MySqlConnector`'s `/// SAFETY` comment, or
     document why `MySqlConnector` shares `MySqlConfig` safely.

### Part B — LC6: Opt-in public `Copy` and `Plain` promises (LD-041)

1. **Syntax & conformance parsing (`src/parser.cpp`, `src/checker.cpp`):**
   - Allow `P impl Copy;` and `P impl Plain;` (and inline `pub struct P impl Copy { ... }`),
     plus conditional generic promises: `Pair<T: Copy> impl Copy;`,
     `Pair<T: Plain> impl Plain;`, or `Pair<T: Copy, U: Copy> impl Copy;`.
   - Reject `impl unsafe Copy` and `impl unsafe Plain` at parse/registration time
     (`E0863` / `E0102`: `"Copy/Plain is structurally checked and cannot be asserted unsafely"`).
   - Reject non-`Copy` / non-`Plain` bounds in `Copy` / `Plain` conditional heads,
     and enforce declaring-module ownership (`E0415`).
2. **Declaration-site checking (LD-041):**
   - For every `Copy` / `Plain` promise on a `struct` or `enum`:
     - Substitute the conditional head's parameter promises (`T: Copy` / `T: Plain`)
       and verify **at the declaration** that all fields (and absence of
       destructor / `linear` / padding / provenance pointers for `Plain`) satisfy
       the promise.
     - If violated, emit an error **at the declaration** naming the first
       failing field, destructor, padding gap, or unpromised type parameter.
   - If a `pub` type omits `impl Copy` (or `impl Plain`), its **public**
     contract withholds `Copy` (or `Plain`) to external/cross-module consumers
     even if its current private fields happen to be copyable or padding-free.
   - **Private inference retained:** Private types (`!public_symbol`) and
     type-checking inside the defining module/private scope? Per LD-041:
     *"Infer privately, allow conditional generic promises and forbid unsafe overrides."*
     Specifically: non-`pub` structs/enums continue to derive `Copy` and `Plain`
     structurally; `pub` structs/enums expose `Copy` / `Plain` only when
     promised (while private fields remain hidden from external callers'
     contracts, and `interface_text` / `std_snapshot` still record layout &
     field dependencies per SC §5 and L4.4).
3. **Migration preview & L11.2 support:**
   - Before flipping the default for `pub` types, provide a preview mode
     (e.g., `--preview-capability-promises` / `clynx fix --migrate LC6`) that
     lists all `pub` structs/enums that currently satisfy `Copy` or `Plain`
     structurally alongside external callers relying on them.
   - Present the preview separately from mechanical fixes so maintainers
     explicitly choose which `pub` types commit to `impl Copy;` / `impl Plain;`
     (especially `Plain`, where accidental zero-padding is not an API guarantee).

## File map

| Area | Files | Change |
| --- | --- | --- |
| Parser & AST | `src/parser.cpp`, `src/crux.hpp` | Parse `impl not X;` (`ConformanceDecl::negated`), parse `impl Copy;` / `impl Plain;` and conditional generic heads, reject `impl unsafe Copy` / `impl unsafe Plain` |
| Capability graph & checker | `src/checker.cpp`, `src/capability_graph.cpp`, `src/capabilities.def`, `src/capabilities.hpp` | Apply `not` opt-outs and `Copy`/`Plain` declaration promises; report `E0863` `"opted out at ..."` with related spans; gate public `Copy`/`Plain` visibility on promises while preserving private inference; keep layout/field dependencies in `interface_text` |
| Lint & diagnostics | `src/lint.cpp`, `src/diagnostic_rules.hpp`, `src/diagnostic_index.inc` | Redundant `impl unsafe X` lint (error in `shipped_std`, warning + `fixes[]` elsewhere); migration preview reporting for LC6 |
| Snapshot & cache | `src/std_snapshot.cpp`, `src/std_snapshot.hpp` | Bump snapshot version; serialize `not_share`/`not_transfer`/`not_reload_safe`/`not_copy` opt-outs and `Copy`/`Plain` promise flags + parameter needs |
| Standard library | `stdlib/std/sql/async_sql.cx`, `stdlib/std/task/reactor.cx`, `stdlib/std/collection/fixed_bit_set.cx`, `stdlib/std/collection/store.cx`, `stdlib/std/sql/pg/conn.cx`, `stdlib/std/sql/tds/conn.cx`, `stdlib/std/sql/mysql/conn.cx`, `stdlib/std/sql/mysql/packet.cx`, plus `pub impl Copy`/`Plain` sweep across `stdlib/std/**/*.cx` | Delete 8 phantom fields, delete redundant `impl unsafe`, fix `MySqlConnector` SAFETY/codec bound, add chosen `impl Copy;` / `impl Plain;` promises on `std` exports |
| Tests & docs | `tests/test_compiler.py`, `tests/test_late_capabilities.py`, `tests/capability_parity.py`, `docs/Crux_Language_Spec.md`, `docs/manual/*`, `docs/migration/language.md` | Negative opt-out tests, `fixed_bit_set` lint test, invalid `Copy`/`Plain` promise declaration errors, private vs public `Copy`/`Plain` visibility tests, migration guide entries |

## Verification

1. **LC3 opt-out & lint checks:**
   - `T impl not Share;` then `need<T>()` (`T: Share`) fails with `E0863` and
     points to the opt-out location (`"opted out at"`). Same for `Transfer`,
     `Copy`, and `ReloadSafe` (`E0864`).
   - Redundant `impl unsafe Share` / `Transfer` / `ReloadSafe` fires as an
     **error** on `fixed_bit_set` / `Handle` / `shipped_std` and as a **warning**
     with mechanical `fixes[]` in user packages.
   - Deleting all 8 phantom fields and fixing `MySqlConnector` keeps all std
     and async SQL tests passing while `OsReactor` remains `!Share + !Transfer`
     and `AsyncConnection` et al. remain `Transfer + !Share`.
2. **LC6 promise checks:**
   - Invalid `pub struct Bad impl Copy { s: String; }` and padded
     `pub struct Pad impl Plain { a: u8; b: u32; }` and `impl unsafe Copy` fail
     at the declaration.
   - Conditional promises (`Pair<T: Copy> impl Copy;`) accept `Pair<i32>: Copy`
     and reject `Pair<String>: Copy` (`E0102`) and reject `Pair<T> impl Copy;`
     at the declaration when `T` lacks `: Copy`.
   - Unpromised `pub struct Hidden { n: i32; }` remains copyable/plain if
     private (`struct Hidden`), while as `pub struct Hidden` external callers
     cannot assume `Copy` or `Plain` until `impl Copy;` / `impl Plain;` is added.
   - Snapshot parity (`capability_parity.py`) and cold/warm/hydrated incremental
     builds match across `stdlib/std` and tests.
