# L5.6 Design Note: Stdlib Consolidation, Canonical Results/Cancel, and Helper Deduplication

> Status — implemented. Reviewed at `a9491b74d`.

Tracks: [language-simplification-roadmap.md](language-simplification-roadmap.md) (`L5.6`).

---

## 1. Deliverables

1. **Stream Interface Consolidation (`std::io::stream`, `std::io::buffered`, `std::io`, `std::fs`)**
   - Added `pub interface BufRead` (`fill_buf`, `consume`) in `stdlib/std/io/stream.agni` and implemented `BufRead` for `SliceReader`.
   - Updated `BufReader<R: Read>` (`stdlib/std/io/buffered.agni`) to implement both `Read` and `BufRead`, added explicit-allocator constructors `BufReader.using(inner, allocator)` and `BufReader.with_capacity_in(size, inner, allocator)` plus `BufReader.allocator()`, exposed `fill_buf` / `consume` / `read_until`, and generalized `read_until` / `read_line<ref R: BufRead>` over any `BufRead` source.
   - Re-exported `BufRead`, `read_line`, and `read_until` in `stdlib/std/io.agni`.
   - Added `Flush` implementation and `File.flush()` on `std::fs::File`.
   - Protocol adapters (`WireStream`, `UpgradeStream`, `AsyncStream`) remain internal/protocol transport adapters rather than duplicate general stream traits.

2. **Delete Ad-Hoc `Result` and SQL Cancel Wrappers (`std::net::async_*`, `std::sql::**`)**
   - Removed `AsyncIoResult<T>` and `AsyncTlsResult<T>` across `stdlib/std/net/async_tcp.agni`, `stdlib/std/net/async_tls.agni`, `stdlib/std/net.agni`, and async SQL drivers; all async TCP/TLS operations now return standard `Result<T, io::Error>` / `Result<T, tls::TlsError>`. Extracted private `DnsOutcome` in `async_tcp.agni` for `blocking::Pool.run` compatibility with `E0301`.
   - Deleted `SqlCancel` and per-connection `cancel_handle()` methods across `stdlib/std/sql/{control,conn,error,wire/driver,sqlite,odbc,testing,async_sql}.agni` and wire/async backends (`pg`, `mysql`, `tds`). Callers use `std::context::Context` (`CancelSource` / `Canceller`) bound via `set_context(&Context)` and detached via `clear_context()`, with pre-call and in-flight cancellation checks in `QueryControl`.

3. **Private Helper Deduplication (`std::string::ascii`, `std::string::view`, `std::encoding::{hex, base64}`)**
   - Added canonical leaf helpers: `ascii::{is_ows, u8.is_ascii_ows, trim_ows_range, trim_ows, bytes_eq_ignore_ascii_case, u8.hex_value, u8.to_hex_lower, u8.to_hex_upper, parse_u64_strict}`, `view::StringView.contains_ignore_ascii_case`, `hex::{append_lower, encode_to_string}`, and `base64::{encode_to, encode_bytes_to}`.
   - Replaced duplicated private hex, base64, OWS trimming, ASCII case-insensitive comparison/contains, and decimal unsigned integer parsers across `http/`, `net/`, `sql/`, `json/`, `encoding/toml/`, `log/`, `fs`, `regex`, `uuid`, `validate`, `crypto/password`, `diag/trace`, and `path` using leaf imports only (`l5-1a-import-hygiene`).

4. **Blocked Test Fixes & Test Coverage**
   - Resolved `E0202` in `stdlib/std/sql/pg/conn.agni` (`flush_nonblocking` / `write_buf_nonblocking`, unblocking `l4-6-sqluuid-snapshot`) and `std::task::Context` -> `std::task::Cx` in `tests/test_l4_2_effect_replay.py` (unblocking `l4-2-effect-replay`).
   - Added `tests/test_l5_6_consolidation.py` covering unique-definition source checks and end-to-end Crux runtime verification of `BufRead`, `BufReader.using`, `File impl Flush`, `AsyncTcpStream` `Result`, `Context` SQL cancellation, and canonical `ascii` / `hex` / `base64` / `StringView` helpers.
