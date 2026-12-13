# Std Driver Extraction Plan & Live QUIC/H3 Measurement (L5.7)

> Status — proposed. Reviewed at `930bfb95e`.

Pre-extraction live import-closure and link-demand measurements plus target package map for
**L5.7** ([LD-038](language-decision-ledger.md#user-decisions-on-2026-12-12),
[roadmap §8](language-simplification-roadmap.md#8-phase-5--std-consolidation),
[A5 §4](lang-review/05-stdlib-consistency-imports.md)).

---

## 1. Live Post-L5.1b / L5.2 / L5.3 QUIC & H3 Measurement

Measured with `C:\repos\cairn-wt\lane-2\build-release\clynxc.exe` (`CLYNX_DAEMON=off`,
`CLYNX_STD_CACHE=off`, Windows x64, `--no-daemon --emit-deps --timings --format json`) against minimal
root `.cx` programs:

| Probe | Std Deps (`stdlib/std/*.cx`) | Cold Check (`modules_checked`, ms) | Reached `sys/vendor/*` Modules | Build / Link Outcome (`build -o probe.exe`) |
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
     `ngtcp2` (`E9002` when vendored `ngtcp2` is absent) because `h3.cx` co-locates pure HTTP/3
     header helpers inside the `ngtcp2`-backed module reachability graph, whereas `http::server` /
     `http::client` link cleanly without `ngtcp2`.
2. **Pre-split `std::sql::pool` coupling confirmed**:
   - `stdlib/std/sql/pool.cx:22-37` currently directly imports `mysql::conn::MySqlConfig`,
     `pg::conn::PgConfig`, `tds::login::TdsConfig`, `sqlite::SqliteOptions`, and
     `wire::driver::WireConnector`, forcing `import std::sql::pool` to load all drivers transitively
     (even triggering pre-existing `pg/conn.cx:4979` errors on a `PoolConfig` probe). Extracting
     drivers requires breaking those concrete config imports behind trait/boxed config registration.
3. **QUIC / H3 placement decision (LD-038)**:
   - **Extract** `std::net::quic*`, `std::http::h3`, and `sys/vendor/ngtcp2.cx` out of `std` into
     first-party packages (`clynx-quic` / `clynx-h3` in `clynx-packages/packages`), keeping only
     HTTP h1/h2 core + `AltSvc` / transport extension hooks in `std::http`. That prevents any `std`
     update or `http::server` build from coupling to `ngtcp2` / QUIC release cadence.

---

## 2. Retention vs First-Party Package Extraction Map (`clynx-packages/packages`)

Workspace root `C:\repos\clynx-packages\packages` currently hosts `rhift`, `syn`, `veyl`, `weft`.
L5.7 extracts non-core drivers and policy libraries into standalone packages while preserving
core abstractions in `stdlib/std`:

### Retained in `stdlib/std` (Core Seam & HTTP)
- **HTTP h1/h2 & shared HTTP/WS types**: `stdlib/std/http.cx`, `stdlib/std/http/message.cx`,
  `stdlib/std/http/server.cx`, `stdlib/std/http/client.cx`, `stdlib/std/http/h2.cx`,
  `stdlib/std/http/websocket/*`, plus vendor leaves `sys/vendor/{awslc,llhttp,nghttp2}.cx`.
- **SQL Core Interface & Pool Seam**: `stdlib/std/sql.cx`, `stdlib/std/sql/conn.cx`,
  `stdlib/std/sql/value.cx`, `stdlib/std/sql/types.cx`, `stdlib/std/sql/error.cx`,
  `stdlib/std/sql/control.cx`, `stdlib/std/sql/dialect.cx`, `stdlib/std/sql/pool.cx` (refactored to
  driver-agnostic `Driver` / `PoolConfig` trait objects with zero `pg`/`mysql`/`tds`/`sqlite`
  imports), `stdlib/std/sql/async_sql.cx`, `stdlib/std/sql/async_sql/driver.cx`, and
  `stdlib/std/sql/testing.cx`.

### Extracted to First-Party Packages (`clynx-packages/packages/`)
| Target Package (Proposed) | Source Files Moved Out of `stdlib/std/` | Notes & Dependencies |
|---|---|---|
| `packages/sql-sqlite` | `sql/sqlite.cx`, `sys/vendor/sqlite.cx` | Depends on `std::sql` (`conn`, `pool` driver trait) + `@link::library("sqlite")`; isolates SQLite C CVE updates from compiler releases |
| `packages/sql-odbc` | `sql/odbc.cx` | Depends on `std::sql` + OS ODBC sys bindings; keeps all `tests/sql_backends.py` & `benchmarks/sql_remote` parity |
| `packages/sql-wire` (or `sql-{pg,mysql,tds}`) | `sql/pg/*`, `sql/mysql/*`, `sql/tds/*`, `sql/wire/*`, `sql/async_sql/{pg,mysql,tds}.cx` | Moves 28 driver files out of `std::sql`; `Pool` / `AsyncPool` connect via registered `Driver` factories |
| `packages/sql-table` (or `weft` / query pkg) | `sql/table.cx` | Moves schema/table convenience DSL out of core SQL seam (per A5 §4) |
| `packages/quic` / `packages/http3` | `net/quic.cx`, `net/quic/{endpoint,engine,error,tls}.cx`, `http/h3.cx`, `sys/vendor/ngtcp2.cx` | Depends on `std::net::{tls,udp}`, `std::http::message`; move pure `alt_svc_value` helper to `std::http::message` or `packages/http3` |
| `packages/smtp` | `net/smtp.cx`, `net/smtp/{auth,client,error,mime,protocol}.cx` | Depends on `std::net::{tcp,tls}`, `std::io`, `std::encoding::base64`; eliminates 56-module/699 ms mail client from `std::net` |
| `packages/validate` / policy helpers | `validate.cx`, `jobs.cx`, `http/conditional.cx`, rotating sink helper (`log/json_logger.cx` rotation extraction or `log-rotate`) | Keeps core `std::log` minimal (structured logger + sink interface) while moving validation rules, job scheduler (`jobs::Pool`/`Handle`), HTTP conditional caching policy, and file rotation policy into packages |

---

## 3. Migration & Verification Plan

1. **Pre-split `std::sql::pool` decoupling**: Introduce `Driver` / `PoolConnector` factory
   interface in `std::sql::pool` and remove lines `22-37`'s direct imports of `MySqlConfig`,
   `PgConfig`, `TdsConfig`, `SqliteOptions`, and `WireConnector`.
2. **Facade deprecation window (`docs/migration/language.md`)**: Provide search/replace mappings
   (`import std::sql::sqlite` -> `import sql_sqlite`, `import std::net::smtp` -> `import smtp`,
   `import std::http::h3` -> `import http3`, etc.) and update `clynx.toml` manifests across
   `clynx-packages/packages/{rhift,syn,veyl,weft}` and `examples/` / `tests/`.
3. **Verification gates**:
   - Re-measure `bare`, `http::server`, `http::client`, and `sql` core closure after extraction:
     verify `std::sql` checks with zero driver imports and `std::http` builds without `ngtcp2`.
   - Run all migrated driver targets (`sql_sqlite`, `sql_odbc`, `sql_wire`, `smtp`, `quic`, `http3`,
     cross-target `windows-x64` / `linux-x64` checks) and `ctest` (`std-index`, `l5-1a-import-hygiene`,
     `l5-1b-link-demand`, `l5-6-consolidation`).
