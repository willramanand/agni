# Std Driver Extraction Plan & Live QUIC/H3 Measurement (L5.7)

> Status — implemented. Reviewed at `930bfb95e`.

Pre-extraction live import-closure and link-demand measurements plus target package map for
**L5.7** ([LD-038](language-decision-ledger.md#user-decisions-on-2026-12-12),
[roadmap §8](language-simplification-roadmap.md#8-phase-5--std-consolidation),
[A5 §4](lang-review/05-stdlib-consistency-imports.md)).

---

## 1. Live Post-L5.1b / L5.2 / L5.3 QUIC & H3 Measurement

Measured with `C:\repos\cairn-wt\lane-2\build-release\agnic.exe` (`AGNI_DAEMON=off`,
`AGNI_STD_CACHE=off`, Windows x64, `--no-daemon --emit-deps --timings --format json`) against minimal
root `.agni` programs:

| Probe | Std Deps (`stdlib/std/*.agni`) | Cold Check (`modules_checked`, ms) | Reached `sys/vendor/*` Modules | Build / Link Outcome (`build -o probe.exe`) |
|---|---:|---:|---|---|
| `bare` (`main() -> 0`) | 0 | 1 (`4.7 ms`) | none | `exit 0` |
| `http::client` (`&client::Client` arg) | 57 | 58 (`186.3 ms`) | `awslc`, `llhttp`, `nghttp2` | `exit 0` |
| `http::server` (`&server::Server` arg) | 69 | 70 (`237.4 ms`) | `awslc`, `llhttp`, `nghttp2` | `exit 0` |
| `net::quic` (`&quic::Endpoint` arg) | 52 | 53 (`103.5 ms`) | `awslc`, `ngtcp2` | `exit 0` (no `quic` call reached) |
| `http::h3` (`&h3::H3Client` arg) | 78 | 79 (`271.1 ms`) | `awslc`, `llhttp`, `nghttp2`, `ngtcp2` | `exit 0` (type only) |
| `http::h3` (`alt_svc_value(443, 3600)` call) | 78 | 79 (`455.3 ms`) | `awslc`, `llhttp`, `nghttp2`, `ngtcp2` | `exit 1`: `E9002: cannot link vendored C: vendored library 'ngtcp2' is not installed` |
| `http::h3` (`H3Client.close` call via fn ptr) | 78 | 79 (`547.1 ms`) | `awslc`, `llhttp`, `nghttp2`, `ngtcp2` | `exit 1`: `E9002: cannot link vendored C: vendored library 'ngtcp2' is not installed` |
| `sql::sqlite` (`&sqlite::SqliteConn` arg) | 49 | 50 (`193.7 ms`) | `sqlite` | `exit 0` (type only) |
| `sql::odbc` (`&odbc::OdbcConn` arg) | 49 | 50 (`145.3 ms`) | none (`odbc` system DLLs) | `exit 0` (type only) |
| `net::smtp` (`&smtp::SmtpClient` arg) | 56 | 57 (`698.7 ms`) | `awslc` | `exit 0` (type only) |

### Measurement Findings
1. **`std::http::h3` imposes a heavy closure & link boundary cost**:
   - Importing `std::http::h3` pulls **78** stdlib modules (`+26` modules over `std::net::quic`, `+9`
     over `std::http::server`, `+21` over `std::http::client`) and increases cold check latency
     to `271–547 ms`.
   - Even calling `h3::alt_svc_value(443, 3600)` (a pure string formatter!) links against
     `ngtcp2` (`E9002` when vendored `ngtcp2` is absent) because `h3.agni` co-locates pure HTTP/3
     header helpers inside the `ngtcp2`-backed module reachability graph, whereas `http::server` /
     `http::client` link cleanly without `ngtcp2`.
2. **Pre-split `std::sql::pool` coupling confirmed**:
   - `stdlib/std/sql/pool.agni:22-37` currently directly imports `mysql::conn::MySqlConfig`,
     `pg::conn::PgConfig`, `tds::login::TdsConfig`, `sqlite::SqliteOptions`, and
     `wire::driver::WireConnector`, forcing `import std::sql::pool` to load all drivers transitively
     (even triggering pre-existing `pg/conn.agni:4979` errors on a `PoolConfig` probe). Extracting
     drivers requires breaking those concrete config imports behind trait/boxed config registration.
3. **QUIC / H3 placement decision (LD-038)**:
   - **Extract** `std::net::quic*`, `std::http::h3`, and `sys/vendor/ngtcp2.agni` out of `std` into
     first-party packages (`agni-quic` / `agni-h3` in `agni-packages/packages`), keeping only
     HTTP h1/h2 core + `AltSvc` / transport extension hooks in `std::http`. That prevents any `std`
     update or `http::server` build from coupling to `ngtcp2` / QUIC release cadence.

---

## 2. Retention vs First-Party Package Extraction Map (`agni-packages/packages`)

Workspace root `C:\repos\agni-packages\packages` currently hosts `rhift`, `syn`, `veyl`, `weft`.
L5.7 extracts non-core drivers and policy libraries into standalone packages while preserving
core abstractions in `stdlib/std`:

### Retained in `stdlib/std` (Core Seam & HTTP)
- **HTTP h1/h2 & shared HTTP/WS types**: `stdlib/std/http.agni`, `stdlib/std/http/message.agni`,
  `stdlib/std/http/server.agni`, `stdlib/std/http/client.agni`, `stdlib/std/http/h2.agni`,
  `stdlib/std/http/websocket/*`, plus vendor leaves `sys/vendor/{awslc,llhttp,nghttp2}.agni`.
- **SQL Core Interface & Pool/Wire SPI Seam**: `stdlib/std/sql.agni`, `stdlib/std/sql/conn.agni`,
  `stdlib/std/sql/value.agni`, `stdlib/std/sql/types.agni`, `stdlib/std/sql/error.agni`,
  `stdlib/std/sql/control.agni`, `stdlib/std/sql/dialect.agni`, `stdlib/std/sql/pool.agni` (refactored to
  driver-agnostic `Driver` / `PoolConfig` trait objects with zero `pg`/`mysql`/`tds`/`sqlite`
  imports), `stdlib/std/sql/wire/{boxed,buf,driver,transport}.agni` (wire driver SPI seam),
  `stdlib/std/sql/async_sql.agni`, `stdlib/std/sql/async_sql/driver.agni`, and
  `stdlib/std/sql/testing.agni`.

### Extracted to First-Party Packages (`agni-packages/packages/`)
| Target Package | Source Files Moved Out of `stdlib/std/` | Notes & Dependencies |
|---|---|---|
| `packages/sql-sqlite` (`sql_sqlite`) | `sql/sqlite.agni`, `sys/vendor/sqlite.agni` | Depends on `std::sql` (`conn`, `pool` driver trait) + `@link::library("sqlite")` + `@link::vendor`; isolates SQLite C CVE updates from compiler releases |
| `packages/sql-odbc` (`sql_odbc`) | `sql/odbc.agni` | Depends on `std::sql` + OS ODBC sys bindings |
| `packages/sql-wire` (`sql_wire`) | `sql/pg/*`, `sql/mysql/*`, `sql/tds/*`, `sql/wire/{cache,conn,secret,sqltext,url}.agni`, `sql/async_sql/{pg,mysql,tds}.agni` | Depends on `std::sql` + `std::sql::wire::{boxed,buf,driver,transport}` SPI |
| `packages/sql-table` (`sql_table`) | `sql/table.agni` | Moves schema/table convenience DSL out of core SQL seam (per A5 §4) |
| `packages/quic` (`quic`) | `net/quic.agni`, `net/quic/{endpoint,engine,error,tls}.agni`, `sys/vendor/ngtcp2.agni` | Depends on `std::net::{tls,udp}`, `@link::library("ngtcp2")` + `@link::vendor` |
| `packages/http3` (`http3`) | `http/h3.agni` | Depends on `packages/quic` + `std::http::{message,qpack,server,types}`; pure `alt_svc_value` retained in `std::http::message` |
| `packages/smtp` (`smtp`) | `net/smtp.agni`, `net/smtp/{auth,client,error,mime,protocol}.agni` | Depends on `std::net::{tcp,tls}`, `std::io`, `std::encoding::base64` |
| `packages/validate` (`validate`) | `validate.agni` | Standalone `@meta::annotation` / structural validation rules |
| `packages/jobs` (`jobs`) | `jobs.agni` | Job pool (`Pool`, `Scope`, `Handle`) annotated with `@runtime::scope("entry" \| "spawn")` |
| `packages/http-conditional` (`http_conditional`) | `http/conditional.agni` | HTTP ETag / `If-None-Match` / byte `Range` / safe-path policy helpers |

---

## 3. Migration & Verification Notes

1. **`std::sql` SPI & visibility**: Driver SPI items in `std::sql::{conn,control,error,types,value,wire/{boxed,buf,driver,transport},async_sql/driver}`, `std::net::{tls,udp,wait}`, `std::context`, and `std::sys::{windows,posix}` expose `pub` seams needed by out-of-tree driver/runtime packages.
2. **Compiler provenance updates (`checker.cpp` / `annotations.cpp`)**: `@link::vendor` replaces `"std.sys.vendor."` prefix checks for `crux_<lib>_*` symbol imports, and `@runtime::scope("entry" | "spawn")` replaces hardcoded `"std.jobs"` scope rules.
3. **Facade updates**: `docs/migration/language.md` documents package import replacements (`import std::sql::sqlite` -> `import sql_sqlite`, `import std::net::smtp` -> `import smtp`, `import std::http::h3` -> `import http3`, etc.).

---

## 4. Post-Extraction Live `--emit-deps` Measurement

Measured after extracting all 48 std files (`agnic.exe`, `AGNI_DAEMON=off`, `AGNI_STD_CACHE=off`,
empty vendor root, Windows x64):

| Probe | Std Deps (`stdlib/std/*.agni`) | Cold Check (`modules_checked`, ms) | Reached `sys/vendor/*` Modules | Build / Link Outcome (`build -o probe.exe`) |
|---|---:|---:|---|---|
| `bare` (`main() -> 0`) | 0 | 1 (`3.4 ms`) | none | `exit 0` |
| `http::client` (`&client::Client` arg) | 57 | 58 (`149.0 ms`) | `awslc`, `llhttp`, `nghttp2` | `exit 0` |
| `http::server` (`&server::Server` arg) | 69 | 70 (`193.1 ms`) | `awslc`, `llhttp`, `nghttp2` | `exit 0` |
| `http` (`&http::Server` arg) | 72 | 73 (`205.2 ms`) | `awslc`, `llhttp`, `nghttp2` | `exit 0` (no `ngtcp2`) |
| `sql` (`&sql::Connection` arg) | 62 | 63 (`190.8 ms`) | none | `exit 0` |
| `sql::pool` (`PoolConfig.default()`) | 61 | 62 (`201.0 ms`) | none | `exit 0` |
| `sql::conn` (`&conn::Connection` arg) | 49 | 50 (`130.4 ms`) | none | `exit 0` |
| `sql::async_sql` (`&async_sql::AsyncConnection` arg) | 58 | 59 (`180.9 ms`) | none | `exit 0` |
