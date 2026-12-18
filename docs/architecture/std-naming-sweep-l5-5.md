# L5.5 Design Note: Stdlib Naming Sweep and Mechanical Consistency

> Status — implemented. Reviewed at `17d99c1ec`.

Tracks: [language-simplification-roadmap.md](language-simplification-roadmap.md) (`L5.5`), [language-simplification-design.md](language-simplification-design.md) (`D5`), and [lang-review/05-stdlib-consistency-imports.md](lang-review/05-stdlib-consistency-imports.md) §3.

---

## 1. Deliverables

1. **`try_` Restricted Exclusively to `fails E` Functions**
   - `std::math` (`stdlib/std/math.agni`, 110 methods): renamed `try_to_*` narrowing checked integer conversions returning `T?` to `checked_to_*`.
   - `std::slice`, `std::collection::ArrayList`, `std::collection::Store`: renamed `try_get_two_mut` returning `TwoMut<T>?` to `checked_get_two_mut`.
   - `std::os::signal` (`SignalListener`): renamed `try_next` returning `Signal?` to `next_nonblocking`.
   - `std::sync::Mutex` and `std::sync::RwLock`: renamed `try_lock` → `lock_if_free`, `try_read` → `read_if_free`, `try_write` → `write_if_free` (all return optional guards).
   - `std::time::clock` (`ManualClock`): renamed `try_advance` returning `Instant?` to `checked_advance`.
   - `std::sql::async_sql` (`AsyncSqlDriver`, `AsyncPgConn`, `AsyncMySqlConn`, `AsyncTdsConn`): renamed `try_close_cursor_nowait` returning `bool` to `close_cursor_nowait`.
   - `std::random::os` (`try_fill`, `OsRng.try_fill_bytes`): converted from `bool` return to `fails RandomError` (`pub enum RandomError impl fmt::Describe, Copy { unavailable }`) and updated all `std::uuid`, `std::http::websocket`, `std::net::dns`, and `std::net::smtp` callers.
   - Kept `try_` functions that genuinely return `fails E` (`std::fmt::Buffer.try_write`, `ArrayList.try_push`, `String.try_push_str`, `FrozenList.try_from_ptr_copy`, `std::string::unicode::try_normalize`, `std::io::buffered`, etc.).

2. **Allocator & Slot-Handle Naming (`using` / `_in` / `spawn_slot` / Heap Defaults)**
   - Constructors & explicit-allocator methods: removed `SmallList.new_in` (use `SmallList.using`), renamed `{FrozenList, FrozenMap, FrozenSet}.empty_in` → `.using`, renamed `FrozenList.try_from_ptr_copy_alloc` / `from_owned_buffer_alloc` / `try_from_owned_keys_alloc` → `*_in`, and standardized `_in(allocator: AllocRef)` on `crypto::password::verify_in`, `crypto::saslprep::prepare_in`, and `string::unicode::try_normalize_in`.
   - Default-heap + `_in` pairs added for allocating helpers that previously forced callers to pass an allocator: `fs::read_file` + `fs::read_file_in`, `process::Command.output` + `Command.output_in`, `string::utf16::to_wide_nul` + `to_wide_nul_in`, and `json::file::{load_reader, load_file}` + `{load_reader_in, load_file_in}`.
   - Non-allocator `_in` collision removed: `std::task::local::spawn_in` renamed to `spawn_slot`.

3. **`Duration` for Time Parameters and Config Fields**
   - `std::http::cookie::SetCookie.max_age(max_age: Duration)` (was `i64` seconds).
   - `std::http::h3::alt_svc_value(port: u16, max_age: Duration)` (was `u64` seconds).
   - `std::sql::sqlite::SqliteOptions.busy_timeout: Duration` (was `busy_timeout_ms: i32`, default `Duration.from_millis(5000)`).
   - `std::sql::pool::PoolConfig.sqlite_busy_timeout: Duration` (was `sqlite_busy_timeout_ms: i32`, default `Duration.from_millis(5000)`).
   - (`SqliteConn.set_busy_timeout_ms` / `Connection.set_busy_timeout_ms` keep explicit `_ms` unit suffix as thin FFI wrappers around `sqlite3_busy_timeout`.)

4. **Canonical Iterator Type Names**
   - Renamed `std::collection::hash_map` iterators: `Keys` → `MapKeys`, `Values` → `MapValues`, `ValuesMut` → `MapValuesMut`.
   - Renamed `std::collection::frozen` iterators: `FrozenKeys` → `FrozenMapKeys`, `FrozenValues` → `FrozenMapValues`.

5. **Unique `<Domain>Error` Names + `fmt::Describe` Compliance**
   - Eliminated all 6 bare `Error` type definitions: `std::io::error::IoError`, `std::json::error::JsonError`, `std::compress::error::CompressError`, `std::crypto::error::CryptoError`, `std::crypto::saslprep::SaslprepError`, and `std::net::quic::error::QuicError`.
   - Deduplicated colliding public error names across `std`: `SqlUrlError` (`std::sql::wire::url`), `MySqlPacketError` (`std::sql::mysql::packet`), `TdsPacketError` (`std::sql::tds::packet`), and `ChannelSendError` / `ChannelTrySendError` / `ChannelTryRecvError` (`std::task::channel`).
   - Added `impl fmt::Describe` + `.description()` on every public error type lacking it: `DylibError`, `NulError`, `CStringError`, `BufFinishError<W>`, `ParseIntError`, `Utf16Error`, `SendError<T>`, `TrySendError<T>`, `TryRecvError`, `ChannelSendError<T>`, `ChannelTrySendError<T>`, `ChannelTryRecvError`, `FormatOverflow`, `RandomError`, plus leaf `fmt::Describe` impls inside `stdlib/std/fmt.agni` for `memory::core::AllocError`, `string::float::ParseFloatError`, and `string::utf8::Utf8Error` (preserving acyclic import hygiene).

6. **`_to` Encoder Append Variants**
   - Added `std::encoding::base64::{encode_nopad_to, encode_url_to, encode_url_nopad_to}`.
   - Added `std::encoding::pem::encode_to`.
   - Added `std::encoding::csv::write_records_to`.
   - Added `std::encoding::xml::writer::write_to`.

---

## 2. Verification & Debt

- **Automated check:** `tests/test_l5_5_naming.py` enforces rules 1–6 across all `stdlib/std/**/*.agni` sources and verifies runtime behavior (conversions, `checked_get_two_mut`, non-blocking locks, `ManualClock.checked_advance`, allocator `_in`/`using`, `SetCookie.max_age(Duration)`, iterator names, `Describe` interpolation, and `_to` encoders).
- **Multi-target check:** All 50 non-`result.agni` facades checked across `windows-x64`, `linux-x64`, and `macos-arm64` (153/153 pairs).
- **Regenerated index:** Updated `docs/std-index.md` via `scripts/gen_std_index.py`.
- **Deferred debt (out of Lane 4 file scope):**
  1. `meta::Field.{get_in, get_mut_in, get_if_in, get_mut_if_in}` remains `_in`-suffixed pending coordinated compiler changes in `src/builtin_roles.hpp`, `src/checker.cpp`, and `src/codegen/instances.cpp`.
  2. `Map.try_insert` behavioral redesign (returning old value or failing on duplicate) remains tracked separately under `R5.10b`.
  3. Update unowned `docs/Agni_Language_Spec.md` prose mentions (`io::Error` around line 667, `try_get_two_mut` around line 416) when spec edits land.
  4. Register `test_l5_5_naming.py` in `CMakeLists.txt`.
