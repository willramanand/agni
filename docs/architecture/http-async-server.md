# std::http async server (G5.1): single async-native transport over per-core shards

> Status — implemented. Reviewed at `6d5078379`.

> **Shipped (G5.1 + G3.5 + G3.6):** Async-native `std::http::server` over per-core `OsReactor` + `LocalExecutor` shards (`AsyncHandler`, `AsyncWebSocket`, `std::http::client::AsyncClient`), cancel-safe async reads preserving the write half for graceful WebSocket `Close(1001)` (G3.5), and transport-derived per-request `Request.scheme` / `Request.is_secure` (G3.6) are implemented.

Owner: G5.1 (`agni-packages/ROADMAP.md` "G5 — std: async serving", G3.5, G3.6, G5.1). Builds directly on L10 / G5.A ([`async.md`](async.md), calls D1126-D1147) and supersedes the temporary hybrid compromises in [`http-perf.md`](http-perf.md) while keeping its zero-copy, coalesced-write, and sharded QUIC wins. Downstream consumer: `packages/weft` D-14 (currently the sole framework consumer).

## 1. Non-negotiable invariants

1. **One server implementation, async-native.** `std::http::server` replaces the existing sync/hybrid transport (`ConnWorkerQueue`, `ConnWorkerPoolShared`, `SpareQueue`, `MonitorPark`, `RawReadAdapter` / `RawWriteAdapter`, `H2DuplexChannel` + `H2_MAX_WS_WORKERS` thread pool, and synchronous `TcpStream` accept/upgrade loops) in place. No parallel "async server" alongside a legacy sync server.
2. **Client pair over one core.** Keep **both** the blocking `std::http::client::Client` (scripts, CLIs, synchronous tools) **and** a new `std::http::client::AsyncClient` (servers, async applications). Server transports, `Client`, and `AsyncClient` share one sans-IO protocol core (`std::http::core::{h1, h2, ws}` + `http3` core).
3. **Per-core shards, `!Transfer` / `!Share` futures.** Every transport (HTTP/1.1 plain + TLS, HTTP/2 over TLS ALPN + h2c, HTTP/3 over QUIC, and WebSocket RFC 6455 + RFC 8441) executes on per-core shard event loops: one `std::task::local::LocalExecutor` paired with one `std::task::reactor::OsReactor` per shard. Handler, middleware, body-stream, and WebSocket futures never require `Transfer` or `Share`.
4. **One zero-ceremony handler contract.** `AsyncHandler` (`async fn handle(self: &Self, ex: &mut Exchange): Response`) is the sole transport contract; plain synchronous functions `fn(&mut Exchange): Response` adapt directly via `SyncHandler` whose zero-await `async fn handle` finishes in one ready poll. Calling `Server.new(...)` or `Server.async_handler(...)` stays single-line for both sync and async handlers.
5. **Cancel safety + per-request security (G3.5, G3.6).** Cancelling an async read leaves the socket and TLS write half intact so upgraded WebSockets deterministically flush `Close(1001)` on shutdown; `std::http::message::Request` carries validated per-request `scheme` / `is_secure`.

## 2. Why replace the current hybrid design

Audit of `stdlib/std/http/` and `packages/weft` at `a1039fa80` shows four structural limits that incremental tuning cannot remove cleanly:

| Area | Current debt | Evidence |
| --- | --- | --- |
| H1 / TLS transport | `ShardCore` handles only keep-alive plaintext H1 polling; active requests, TLS streams, and WS upgrades still hop onto OS worker threads (`ConnWorkerQueue`) or pun `&mut S` through unsafe `RawReadAdapter`/`RawWriteAdapter` vtables. | `stdlib/std/http/server.agni:101-193, 2510-2670` |
| H2 & RFC 8441 WS | `H2DuplexChannel` bridges `nghttp2` to up to `H2_MAX_WS_WORKERS = 1024` OS threads via `Mutex<H2DuplexInner>` + `rx_cv`/`tx_cv` condvars. | `stdlib/std/http/h2.agni:104-170` |
| H3 dispatch | `http3::serve_handler_endpoint_with_drain` invokes synchronous `Fn(Request): Response + Share + Transfer` with no per-exchange `Context`; `weft/src/h3.agni` clones the listener `ctx` for every request. | `packages/http3/src/lib.agni:2663-2672`; `packages/weft/src/h3.agni:28-32` |
| Cancel & half-close (G3.5) | `TcpStream` cancel installs `stream_abort_hook` calling `CancelIoEx` + `shutdown(SD_BOTH)` / `SHUT_RDWR`, destroying the write half of H1/TLS WebSockets (`STD_H1_CANCEL_KEEPS_WRITE_HALF = false`). | `stdlib/std/net/tcp.agni:1506-1536`; `packages/weft/tests/m3_ws.agni:1045` |
| Scheme tracking (G3.6) | `Request` drops `:scheme` and records no TLS flag; mixed `http`/`https` listeners cannot distinguish origins per request. | `stdlib/std/http/message.agni:80-135` |

## 3. Architecture: per-core shards (`OsReactor` + `LocalExecutor`)

```text
                        ┌────────────────────────────────────────┐
                        │       Listener / Accept Fan-Out        │
                        │ Linux TCP: SO_REUSEPORT per shard      │
                        │ Win TCP:   acceptor -> shard inbox     │
                        │ QUIC/H3:   CID-tagged demux -> inbox   │
                        └─────────┬──────────────────┬───────────┘
                                  │                  │
                 ┌────────────────▼────────┐   ┌─────▼───────────────────┐
                 │      Shard 0 Thread     │   │      Shard K Thread     │
                 │ ┌─────────────────────┐ │   │                         │
                 │ │ OsReactor           │ │   │  ... (same topology)    │
                 │ │  - poll::Poller     │ │   │                         │
                 │ │  - 4-ary timer heap │ │   │                         │
                 │ └─────────┬───────────┘ │   └─────────────────────────┘
                 │           │ wakes       │
                 │ ┌─────────▼───────────┐ │    Slow-runner watchdog:
                 │ │ LocalExecutor       │ │    If `poll` stalls > threshold,
                 │ │  - MPSC ready queue │ │───▶ isolate stalled shard + wake
                 │ │  - `running` guard  │ │    replacement shard; only detached
                 │ │  - Task/Op slab     │ │    idle conns (`Transfer`) migrate
                 │ └─────────┬───────────┘ │
                 │           │ drives      │
                 │ ┌─────────▼───────────┐ │    Explicit blocking work:
                 │ │ Sans-IO Conn +      │ │    `await pool.run(...)`
                 │ │ Request/WS Tasks    │ │───▶ `std::task::blocking::Pool`
                 │ │ (!Transfer,!Share)  │ │    (DNS, sync drivers, CPU jobs)
                 │ └─────────────────────┘ │
                 └─────────────────────────┘
```

### 3.1 Shard ownership and executor pairing

Each shard thread owns one strictly thread-confined `ShardCore` (`not Share, not Transfer`) containing:
- `reactor: OsReactor` (`std::task::reactor::OsReactor`: `poll::Poller` using IOCP + `\Device\Afd` on Windows, `epoll` on Linux, `kqueue` on macOS, plus the G5.A 4-ary timer heap `register_timer` removing the 63-handle Windows timer ceiling).
- `exec: LocalExecutor` (`std::task::local::LocalExecutor`: G5.A intrusive atomic MPSC ready queue, `running` slot state, and `task::Spawner` implementation used by `task::Group` / `LocalExecutor.spawn_in`).
- `slab: RequestOpSlab`: size-classed freelist sized at `serve` startup from `OpVtable.size` / `align` of the registered `AsyncHandler`, holding `task::ErasedOp<Response>` frames with zero heap allocation on the steady-state path (oversized dynamic closures fall back to heap allocation and increment a `ServerEvent` / slab-overflow counter).
- `blocking_pool: &blocking::Pool` (`std::task::blocking::Pool`, shared across shards, bounded by `ServerLimits.blocking_threads`, elastic on demand and joined deterministically on server drop).

Default shard count = `limits.workers` when non-zero, else `thread::available_parallelism()` (`benchmarks/http/run.py` pins CPU affinity after launch and passes `--server-threads`, so respecting `limits.workers` stays mandatory).

### 3.2 Accept and packet distribution

- **Linux TCP/TLS**: Bind one `AsyncTcpListener` per shard with `SO_REUSEPORT` (`backlog` from `ServerLimits`). Each shard's `OsReactor` polls its own listener socket directly, eliminating cross-thread accept handoff and lock contention.
- **Windows TCP/TLS**: Windows `SO_REUSEPORT` does not hash-distribute TCP `accept` across distinct listening handles. A dedicated async acceptor task (or round-robin `AcceptEx` pump on Shard 0) accepts `AsyncTcpStream`s and pushes new connections into target shard MPSC queues (`try_wake`), waking the target `OsReactor` via its `PollWaker`. Connection admission enforces global atomic `max_connections` (returning HTTP `503` on saturation rather than dropping silently).
- **QUIC / HTTP/3 (`packages/http3`)**: Keep the `http-perf.md` S13/Handoff-4 `Engine.split` + `Endpoint.split` demux with keyed shard-tagged CIDs, round-robin first-flight DCID table, `TX_SEGMENTS` GSO/USO batching, and the O(log N) timer heap. Replace its manual `1 ms` / `25 ms` `pump_once` loop with `OsReactor` UDP readiness + `register_timer` + shard inbox wake. When a datagram wakes a shard, `H3ConnCore` drives QUIC streams and spawns request/upgrade tasks directly onto that shard's `LocalExecutor`.

### 3.3 Slow-runner handoff safety net vs `blocking::Pool`

Handler futures are `!Transfer + !Share` so callers can keep request-local borrows, shard caches, and `Group` nurseries lock-free. Two complementary mechanisms keep blocking work from stalling co-located connections:

1. **Intended path — `std::task::blocking::Pool`**: CPU-heavy tasks, synchronous SQL drivers, blocking filesystem calls, and DNS resolution (`async_tcp` already migrates DNS here in G5.A A2.8) call `await pool.run(new fn [move ...]() { ... })`. The calling task suspends cleanly on the shard while worker threads execute the `Transfer` closure.
2. **Safety net — Isolated shard spillover + detached idle migration**: Following the validated Handoff-4 pattern (`busy_seq` / `armed_seq` two-tick preemption guard in `http-perf.md`), a lightweight monitor inspects each shard's `poll_started_at` tick. Because a running `!Transfer + !Share` task frame may hold live `&` / `&mut` borrows into its `ShardCore` (`LocalExecutor`, `OsReactor`, `RequestOpSlab`), **active shard state is never moved or touched from another thread while a poll is in flight**:
   - When a shard stalls in `poll` beyond `limits.handoff_threshold` (default `2 ms`, configurable; two consecutive ticks to defeat host preemption false positives), the monitor marks that shard `draining_handoff`, removes it from accept/inbox routing, and promotes a spare healthy thread carrying its **own** fresh `OsReactor` + `LocalExecutor` + slab.
   - What migrates across threads is **strictly detached, borrow-free `Transfer` state**: unstarted sockets in the lock-free accept inbox, plus quiescent idle keep-alive connections (`IdleConn { stream, reader, ... }` where no request frame is active and `clear_read_reg()` / `clear_write_reg()` cleared all `OsReactor` registrations; `AsyncTcpStream` and `AsyncTlsStream<AsyncTcpStream>` are already `Transfer` per `async_tls.agni:62-63`).
   - Meanwhile, the stalled thread stays strictly isolated until its blocking `poll` returns: it finishes its already-pinned local frames safely on the same thread (pushing any newly idle keep-alive connections out through `Transfer` migration between polls) and rejoins the spare pool once `live == 0`. Result: zero cross-thread races on `!Share` state and zero head-of-line stalling for healthy or idle connections.

## 4. Shared sans-IO protocol core

Protocol parsing, state machines, flow control, header validation, and wire framing move into pure sans-IO types under `std::http::core` (plus `packages/http3` for HTTP/3). Zero socket syscalls, zero mutexes, zero threads inside any core.

| Module | Sans-IO Core | Drives | Consumers |
| --- | --- | --- | --- |
| `std::http::core::h1` | `H1ServerCore`, `H1ClientCore` | `llhttp` (`parser.agni`) zero-copy slice feed + header validation + keep-alive/chunked state + response `IoVec` gather (head + body in one write) | `Server`, `Client`, `AsyncClient` |
| `std::http::core::h2` | `H2Core` | `nghttp2` session callbacks (`mem_recv2` / `mem_send2` bounded by `H2_FLUSH_CAP = 256 KiB`), window tuning (`>= 1 MiB` stream / `4 MiB` conn), per-stream Rx/Tx byte rings | `Server`, `Client`, `AsyncClient` |
| `std::http::core::ws` | `WsConnCore` | RFC 6455 frame codec (`websocket/frame.agni`), incremental UTF-8 (`Utf8IncrementalChecker`), handshake (`websocket/handshake.agni`), RFC 8441 Extended `CONNECT` over H2 byte streams | `AsyncWebSocket` (server + client), sync `WebSocket` (`Client`) |
| `packages/http3` | `H3Core` | `ngtcp2` / `quic::Engine`, QPACK Huffman, `FLAG_MORE` stream packing, bounded frame limits, `GOAWAY` | `Server` H3 endpoint, `H3Client` (sync + async) |

### How transport loops drive a sans-IO core

Every transport task runs a single-task cooperative I/O pump over its byte stream (`AsyncTcpStream`, `AsyncTlsStream<AsyncTcpStream>`, or QUIC `Endpoint`):
- **HTTP/1.1 connection task** reads into its connection ring buffer (`AsyncRead`), feeds `H1ServerCore.feed(slice)`:
  - When request head completes, acquires a `RequestOpSlab` slot (or heap fallback), creates `Exchange` (with `BodyRx` handle borrowing/referencing the stream's bounded body queue on the same shard), spawns the request task onto `LocalExecutor` (via `task::Group` or executor spawn), and yields back to either read body chunks / pipeline / watch socket EOF+cancel while the handler runs!
  - Response head + ready body slice coalesce into a single write buffer (`writev` / single TLS record in `AsyncTlsStream`), eliminating the 2-3 separate `write_all` syscalls noted in `http-perf.md` §2.2.
- **HTTP/2 connection task** replaces `H2DuplexChannel` + `H2_MAX_WS_WORKERS`:
  - One connection task pumps `AsyncRead` -> `H2Core.recv(...)` and `H2Core.send(...)` -> coalesced `AsyncWrite`.
  - Incoming streams allocate a shard-local stream slot (no `Mutex`, no `Condvar` — plain shard-local `StreamSlot` storing `RxRing`, `TxRing`, read/write `Waker`s, `Context` cancel hook).
  - Request and RFC 8441 WebSocket tasks run on the **same shard `LocalExecutor`** as the H2 connection loop: writing to `BodyWriter` or `AsyncWebSocket` copies bytes into the stream's bounded `TxRing` and calls `conn_waker.wake()` (zero OS condvar/thread wakeup!), then suspends on `TxRing` backpressure if the stream/connection window is full.

## 5. `std::http::message`, `Exchange`, async bodies, and G3.6

### 5.1 G3.6: Per-request `scheme` and `is_secure` on `Request`

Currently `std::http::message::Request` omits scheme and TLS origin, breaking RFC 6454 origin comparison in `weft/src/ws.agni` when HTTP and HTTPS listeners coexist. Add to `Request` (`stdlib/std/http/message.agni`):

```agni
pub enum Scheme: u8 impl Copy, Eq {
    http = 0,
    https,
    ws,
    wss,
}

pub fn Scheme.as_str(self: Self): StringView { ... }
pub fn Scheme.is_secure(self: Self): bool {
    return match self { .https | .wss => true, _ => false };
}

pub struct Request {
    pub scheme: Scheme;      // populated by transport; default `.http` in constructors
    pub is_secure: bool;     // true iff underlying transport is TLS or QUIC
    // ... existing fields: method, raw_method, uri, version_major, version_minor, headers, ...
}
```

**Normalization & anti-spoofing rules:**
- **H1 plain**: `scheme = is_ws_upgrade ? .ws : .http`, `is_secure = false`. (Any non-origin-form `http://` absolute-form URI is validated; an attacker sending `https://` over plaintext TCP never flips `is_secure` to `true`.)
- **H1 over TLS**: `scheme = is_ws_upgrade ? .wss : .https`, `is_secure = true`.
- **H2**: Validate `:scheme` pseudo-header (`http` or `https`, else `400`). Transport enforces consistency with TLS presence: `:scheme: https` requires active TLS (`is_secure = true`); plaintext `h2c` permits only `:scheme: http` (`is_secure = false`). Extended `CONNECT` (`:protocol = websocket`) sets `.wss` / `.ws` based on `is_secure`.
- **H3**: Always QUIC TLS 1.3 (`is_secure = true`); `:scheme` must be `https` (`400` otherwise).
- **Builders / tests**: `Request.new(...)` defaults to `scheme: .http, is_secure: false`; add `Request.with_scheme(self, scheme: Scheme): Self` (`is_secure` synced via `scheme.is_secure()`, plus override helper for trusted tests).

### 5.2 `Exchange` keeps `Context` (supersedes A0 #1) & ambient `task::Scope`

Per G5.A D1129 (`docs/architecture/async.md`), std async leaves observe the ambient `task::Scope` carried on `Cx` (`cx.check()`, `cx.reason()`, `cx.is_cancelled()`, `cx.deadline()`) without needing explicit `&Context` parameters everywhere, **and** per G5.1, `Exchange` explicitly retains `ctx: Context` (`std::context::Context`) so:
1. Context hierarchies form one cancellation tree:
   `server_ctx` (graceful drain) -> `conn_ctx` (socket EOF / H2 GOAWAY / peer reset) -> `req_ctx` (per-request timeout / H2 `RST_STREAM` / server drain deadline).
2. Before polling `H.handle(&mut ex)`, the shard links `req_ctx` into the task's `task::Scope` via `std::task::scope::from_context(&ex.ctx)` (`stdlib/std/task/scope.agni:95`), so ambient `cx.check()` / `cx.reason()` and explicit `ex.context()` observe the exact same cancellation tree (replacing `weft`'s old `dispatch_with_context` workaround and superseding A0 #1).
3. `Exchange.from_parts(req, body, ctx)` / `Exchange.into_parts(self)` continue working cleanly for in-memory tests and custom dispatchers, while `Exchange` becomes an async-capable ref/owned handle tied to the shard stream slot:

```agni
pub ref struct Exchange {
    pub req: Request;
    ctx: Context;
    body: AsyncBodyReader;
    // transport-internal upgrade hook (H1 / H2 / H3 capability)
}

pub fn Exchange.context(self: &Self): &Context { return &self.ctx; }
pub fn Exchange.body(self: &mut Self): &mut AsyncBodyReader from self { return &mut self.body; }
pub async fn Exchange.read_body(self: &mut Self, max_bytes: usize): ArrayList<u8> fails HttpError { ... }
pub async fn Exchange.upgrade_ws(self: &mut Self, cfg: WsServerConfig): AsyncWebSocket fails HttpError { ... }
```

### 5.3 Async body read & write streaming

- **Request body (`AsyncBodyReader impl AsyncRead`)**:
  - Reads directly into the caller's `SliceMut<u8>` (zero intermediate `ArrayList` allocation per chunk; valid across `await` once G5.A A1.5 lifts `E0209` for `async fn`).
  - Applies `max_body_bytes`, `body_read_timeout`, and per-stream flow control (`H2` `WINDOW_UPDATE` consumed accounting / `H3` stream credit) automatically as bytes are read by the handler, preventing unconsumed-body memory DoS.
  - Dropping `AsyncBodyReader` unread drains up to a bounded small discard threshold (for H1 keep-alive connection reuse) or closes/resets the stream cleanly.
- **Response body (`ResponseBody` / `AsyncBodyWriter impl AsyncWrite`)**:
  - Replace synchronous `ChunkProducer` / `ChunkPoll` polling (`message.agni:298-311`) with async streaming over L10.10 `FnOnce` + `Operation` bounds (no `AsyncFnOnce`):
    ```agni
    pub fn Response.stream_with<F: FnOnce(&mut AsyncBodyWriter): O + Transfer, ref O: task::Operation>(
        status: Status,
        writer_task: F
    ): Response // requires O.Output = void (or Result<void, IoError>)
    ```
    (Constructs `Response` synchronously without an await, alongside `Response.bytes`, `Response.text`, `Response.json`, and `Response.file(path, ctx)`.)
  - `AsyncBodyWriter` implements `std::net::async_tcp::AsyncWrite`. `poll_write` suspends cleanly when the kernel socket buffer (`EAGAIN`), TLS send buffer, or H2/H3 peer window is full — **true end-to-end backpressure**, zero 25 ms retry timers, and zero intermediate full-response buffering.
  - Fast-path `Response.file` uses `blocking::Pool` file reads or platform `TransmitFile` / `sendfile` when plaintext H1, falling back to zero-copy chunk pump on TLS / H2 / H3.

### 5.4 WebSocket (`AsyncWebSocket`)

- `try await ex.upgrade_ws(cfg)` validates headers/subprotocol/origin (`WsServerConfig`), commits `101 Switching Protocols` (H1) or `200 OK` (H2 Extended `CONNECT`, RFC 8441), transitions the shard connection/stream to framed WS state via `WsConnCore`, and returns `AsyncWebSocket` running directly on the same shard task (no `UpgradeCallback`, no `H1ErasedUpgradeStream`, no `H2DuplexChannel` thread!).
- Public surface (direct `async fn` methods; `task::Stream` / `async gen fn` stay deferred per L10.10 `async-ergonomics-and-lending.md` §6):
  - `pub async fn AsyncWebSocket.recv(self: &mut Self): websocket::Message? fails WsError` (`null` on clean close)
  - `pub async fn AsyncWebSocket.send(self: &mut Self, msg: websocket::Message) fails WsError`
  - `pub async fn AsyncWebSocket.close(self: &mut Self, code: u16, reason: StringView) fails WsError`
- Graceful close on exit/cancel uses L10.8 `defer await task::shield_for(close_grace, ws.close_if_open(1001, "going away"))` inside the async WebSocket task (never non-existent `async drop fn`), while sync `drop fn AsyncWebSocket` only drops pending reactor watches and releases stream buffers cleanly without blocking.

## 6. Handler contract, local task spawning, and `Scope` propagation

### 6.1 Zero-ceremony handler interface and adapters

```agni
pub interface AsyncHandler {
    async fn handle(self: &Self, ex: &mut Exchange): Response;
    fn limits(self: &Self): ServerLimits;
    fn has_server_events(self: &Self): bool;
    fn emit_server_event(self: &Self, event: &ServerEvent);
}

// Adapter wrapping any synchronous plain function / Share+Transfer closure:
pub struct SyncHandler<F: Fn(&mut Exchange): Response + Share + Transfer> impl AsyncHandler {
    func: F;
    limits: ServerLimits;
}

pub async fn SyncHandler.handle(self: &Self, ex: &mut Exchange): Response {
    // 0 awaits -> single ready poll, zero heap allocation (transport fast-paths Poll.ready on poll #1).
    return (self.func)(ex);
}
```

- **Minimal ceremony at call sites**: `Server.new<F: Fn(&mut Exchange): Response + Share + Transfer>(handler: F)` for plain sync fns, `Server.async_handler<F: Fn(&mut Exchange): O + Share + Transfer, ref O: task::Operation>(handler: F)` (where `O.Output = Response`, accepting `async fn` items and `async fn(...)` closures directly per L10.10 without separate `AsyncFn*` interfaces!), plus `serve<H: AsyncHandler + Share + Transfer>(h: &H, ...)` directly for routers/frameworks like `weft::App`.
- Dispatch from transport uses static generic monomorphization (`H: AsyncHandler + Share`) erased once per shard into `task::ErasedOp<Response>` (`OpVtable`) for slab storage — **zero heap allocation per request**, matching `async.md` D1138 and `async-ergonomics-and-lending.md` §2.

### 6.2 `task::Group` and proposed `task::spawn_local`

- Within any async handler or upgraded WebSocket task, sibling local tasks on the **same shard thread** (`!Transfer`, `!Share`, borrow-safe over handler locals) spawn natively through shipped `std::task::group::Group<O>` (backed by the shard `LocalExecutor`'s `task::Spawner` via `Cx.spawner`) or inline `task::join` / `task::select`:
  - Ideal for WebSocket full-duplex read/write loops (`task::join` or `Group`), fan-out downstream `AsyncClient` calls (`task::join`), or SSE producers.
- **Proposed G5.1 helper (`task::spawn_local`)**: If real-world handlers or `weft` need detached fire-and-forget local child handles tied to request scope without declaring an explicit `Group<O>`, G5.1 adds `task::spawn_local` as a thin convenience wrapper over `Cx.spawner` / shard `LocalExecutor.spawn_in` rather than assuming it already exists in `std::task` today.
- **Automatic `Scope` propagation**: `Group` derives child scopes via `CancelScope.child_of(&cx.scope)` (implemented in `std::task::group`, backed by `std::task::scope::from_context(&ex.ctx)`): cancelling the request, connection, or server wakes every pending leaf (`cx.check()`) on the very next poll.

## 7. G3.5: Cancel-safe reads & half-close preservation

### Root cause today
`std::net::tcp::stream_abort_hook` (`stdlib/std/net/tcp.agni:1506-1536`) binds to `TcpStream` via `ctx.hook_raw`. When `ctx` cancels (e.g., server shutdown or idle read timeout), the hook executes:
- Windows: `CancelIoEx(sock, null)` + `wsa_shutdown(sock, 2)` (`SD_BOTH`)
- Linux / macOS: `sys_shutdown(fd, 2)` (`SHUT_RDWR`)

Closing `SD_BOTH` / `SHUT_RDWR` tears down the TCP write half synchronously inside the cancel hook. An upgraded H1 WebSocket handler waking from `.cancelled` cannot write a `Close(1001)` frame; the peer receives `EOF` instead (`STD_H1_CANCEL_KEEPS_WRITE_HALF = false` in `packages/weft/tests/m3_ws.agni:1045`).

### G5.1 fix (transport + leaf contract)
1. **Non-destructive readiness cancel (`AsyncTcpStream`, `AsyncTlsStream`)**:
   - Async streams never attach `stream_abort_hook` (`SD_BOTH`) to `AsyncReadOp`.
   - `AsyncTcpStream.poll_read` checks ambient cancellation (`cx.check()`) and, on `would_block`, calls `cx.register_socket(sock, task::SOCKET_READABLE)` (`stdlib/std/net/async_tcp.agni:370`), storing the returned `Registration` in `self.read_reg`. When cancelled, `AsyncReadOp` drops (`drop fn AsyncReadOp`), invoking `stream.clear_read_watch()` (`self.read_reg = null`) and waking/returning `IoError { kind: .cancelled }` **without mutating socket shutdown flags or TLS cipher state**.
   - **Important TLS invariant**: `AsyncTlsStream.poll_read` may need temporary socket writes during TLS handshake/rekey, and `poll_write` may need temporary socket reads during TLS 1.2 renegotiation (already disabled for HTTP security; TLS 1.3 post-handshake uses unidirectional KeyUpdate/NewSessionTicket). Keeping the socket write half open when `AsyncReadOp` cancels ensures outbound TLS records (`AsyncTlsStream.poll_write` + `close_notify`) remain completely valid and ordered on the shard.
2. **Upgraded WebSocket shutdown sequence**:
   - Server shutdown cancels `ws_read_scope` (or `conn_ctx` -> bridged `Scope`), waking `ws.recv()` immediately via `cx.check()`.
   - The write half (`AsyncWrite`) stays open. Handler code (or `defer await task::shield_for(close_grace, ...)` on task exit) writes WebSocket `Close(1001)` under a shielded `close_grace` window (e.g. `2 s`), flushes TLS/TCP, and cleanly shuts down `.write`.
   - Only after `close_grace` expires (or `Drain` hard timeout hits) does the shard close the underlying socket fd/`SOCKET`.
3. **Verification flip**: Once landed, flip `STD_H1_CANCEL_KEEPS_WRITE_HALF = true` in `packages/weft/tests/m3_ws.agni:1045` so H1 plain, H1 TLS, H2, and H3 upgraded WebSockets all satisfy the identical `Close(1001)` + peer-close-before-deadline assertions.

## 8. Graceful shutdown drain state machine

```text
  Running ──(ctx cancelled / begin_shutdown)──▶ Draining(deadline = now + drain_timeout)
                                                   │
   ┌───────────────────────────────────────────────┤
   ├─ Listeners: stop accept immediately; drop / close listener FDs
   ├─ Idle H1 conns: close immediately (TLS close_notify + FIN)
   ├─ Active H1 reqs: mark Connection: close; let in-flight finish until deadline
   ├─ Active H2 conns: send GOAWAY(max_stream_id, NO_ERROR); keep pumping open streams
   ├─ Active H3 conns: send H3 GOAWAY; drain active QUIC request streams
   └─ Upgraded WS (H1/H2): cancel read scope (write half OPEN per G3.5), defer await
                           shield_for(close_grace, ws.close(1001)) + flush
                                                   │
                                        (all live == 0  OR  now >= deadline)
                                                   ▼
                                        ForceAbort ──▶ cancel req scopes, let active
                                                       `defer await shield_for(...)`
                                                       cleanup finish brief grace,
                                                       close remaining sockets,
                                                       join shards & blocking Pool
```

- All shard loops return deterministically only when `live == 0` or `drain_timeout` elapses and sockets/pools have joined. Zero orphaned worker threads (`ThreadSanitizer` + `shutdown_latency.agni` clean).

## 9. `std::http::client::AsyncClient` (paired with blocking `Client`)

Both clients drive the exact same sans-IO `std::http::core::{h1, h2, ws}` + `http3` engines:

| Capability | `std::http::client::Client` (kept) | `std::http::client::AsyncClient` (new) |
| --- | --- | --- |
| Use case | Sync scripts, CLI tools, build helpers | Servers, concurrent fan-out, async CLI apps |
| Underlying IO | Blocking `TcpStream` / `TlsStream<TcpStream>` + `H3Client` | `AsyncTcpStream` / `AsyncTlsStream<AsyncTcpStream>` + async `H3Client` on active `OsReactor` |
| Connection pool | `Mutex`-guarded `MAX_POOL_CONNS = 64` | Shard-local lock-free pool (`!Share` fast path) + optional `SharedClientPool` (`Transfer`) |
| Redirects / TLS / Limits | Identical `ClientConfig`, `RedirectPolicy`, `ClientRequest` | Same config/types (`ClientRequest` shared unchanged) |
| Streaming body | `ClientResponse` `Read` | `ClientResponse` implementing `AsyncRead` (`await resp.bytes()` / `await resp.json<T>()`) |
| Execution | `client.send(&ctx, req)` | `try await client.send(req)` (ambient `Cx`) |

## 10. Migration impact on `packages/weft` (D-14) & `packages/http3`

`packages/weft` is the only consumer; breaking legacy server glue cleanly removes existing workarounds:

1. **`packages/weft/src/host.agni`**: Replace synchronous multi-thread `serve_*` dispatchers across `.http`, `.https`, `.https_reloadable`, and `.h3` listeners with one async shard host (`http::serve` + `http3` endpoint sharing `LocalExecutor`/`OsReactor` shards and `ReloadableTls`).
2. **`packages/weft/src/h3.agni`**: Delete `serve_endpoint_with_drain`'s synchronous `fn(Request): Response` + `ctx.clone()` wrapper (`// std's HTTP/3 handler has no per-exchange Context`). `packages/http3` adopts `http::AsyncHandler` directly so H3 requests receive per-stream `Exchange` with per-request cancellation `Context`.
3. **`packages/weft/src/router.agni` & `middleware.agni` & `di.agni`**: `App.handle(&self, ex: &mut Exchange): Response` becomes `async fn` implementing `http::AsyncHandler`. Middleware chains await downstream handlers directly without boxing or thread hops; DI `ServiceScope` lives across `await` naturally inside pinned request frames.
4. **`packages/weft/src/ws.agni`**: Rewrite `WsSession` around `AsyncWebSocket`; delete `UpgradeCallback` / `UpgradeStream` adapter glue and H1 half-close warnings.
5. **`packages/weft/src/auth.agni` / `ws.agni` (G3.6)** & **`tests/m3_ws.agni` (G3.5)**: Switch WS same-origin tuple check from listener-global heuristic to `req.scheme` / `req.is_secure`; flip `STD_H1_CANCEL_KEEPS_WRITE_HALF = true`.

## 11. Implementation phases & file map

### Phase breakdown
1. **P1 — Sans-IO cores & G3.6**: Add `Request.{scheme, is_secure}` (`stdlib/std/http/message.agni`). Extract `std::http::core::{h1, h2, ws}` out of `server.agni`, `h2.agni`, `parser.agni`, `websocket/`. Keep existing blocking `Client` wired to `core` first (regression test gate).
2. **P2 — Shard loop + `AsyncHandler` + H1 plain/TLS**: Build `ShardCore` (`OsReactor` + `LocalExecutor` + `RequestOpSlab` + `blocking::Pool` + handoff monitor), async `Exchange` / `AsyncBodyReader` / `AsyncBodyWriter`, `Server`, and H1/TLS connection tasks. Run G3.5 `AsyncReadOp` cancel-safety tests.
3. **P3 — H2 + WebSocket (`RFC 6455` + `RFC 8441`)**: Wire `H2Core` onto shard-local stream slots (delete `H2DuplexChannel` + `H2_MAX_WS_WORKERS`), ship `AsyncWebSocket` + `ex.upgrade_ws`, delete sync server transport & `RawReadAdapter`/`RawWriteAdapter`.
4. **P4 — `AsyncClient` + HTTP/3 convergence**: Add `std::http::client::AsyncClient` sharing `core::{h1, h2, ws}`. Migrate `packages/http3` `serve_*` onto `std::http::server::AsyncHandler` + shard `LocalExecutor`/`OsReactor` (retiring custom `pump_once`).
5. **P5 — `weft` D-14 port & full test verification**: Port `weft`, flip `STD_H1_CANCEL_KEEPS_WRITE_HALF = true`, port full `cairn` + `weft` suites on Linux & Windows.
6. **P6 — Quiet-window benchmark gate**: Measure vs pre-G5.1 baseline (`benchmarks/http/run.py`) and sign off.

### Security review checkpoints (high-effort audit)
- **Untrusted parser & limits**: `llhttp` smuggling, `nghttp2` `RST_STREAM`/continuation/window floods, QPACK/H3 bounded buffering (`h3_limits`, `h3_truncated`), `:scheme` spoofing checks (G3.6).
- **Resource exhaustion**: global atomic `max_connections` enforcement, slowloris `head_read_timeout` / `body_read_timeout` via `OsReactor` timer heap, WS frame/message/fragment caps.
- **Memory & concurrency safety**: `ShardCore` handoff ownership transfer vs `LocalExecutor` `running` state (`E0210` pin rules + TSan on Linux), `ReloadableTls` atomic swap lifetime across active TLS sessions, zero leak on request task abort.

## 12. Verification, test porting plan, and benchmark gate

### 12.1 HTTP test suite porting (`tests/std_os/http/`)

Every test in `tests/std_os/http/` must pass on **both Linux and Windows** (plus Linux ASan and TSan on handoff/shutdown/WS stress tests):

| Group | Existing files to port / verify | Key assertions |
| --- | --- | --- |
| H1 shards, raw & limits | `h1_shards.agni`, `server_raw.agni`, `slowloris.agni`, `tls_input_ready.agni`, `tls_slowloris.agni`, `https_hardening.agni` | Slowloris idle header/body deadlines via timer heap (no 63-handle cap); slow-runner shard handoff fires only on true poll stall; TLS SNI & reload clean |
| Streaming & multipart | `stream_pending.agni`, `streaming_multipart.agni`, `into_parts_ctx.agni`, `compress.agni`, `cookies.agni` | Async `AsyncBodyReader` / `AsyncBodyWriter` backpressure with slow consumer; `Exchange.{context, into_parts}`; `Request.{scheme, is_secure}` (new G3.6 cases) |
| H2 & flow control | `h2_reset_drain.agni` | Concurrent slow + fast streams without batch starvation; `RST_STREAM` mid-bulk-send cancels stream task cleanly; `GOAWAY` drain |
| H3 / QUIC | `h3_goaway.agni`, `h3_limits.agni`, `h3_shards.agni`, `h3_trailers.agni`, `h3_truncated.agni` | Async H3 `Exchange` carries per-stream `Context`; `GOAWAY` two-phase drain; shard handoff + CID routing |
| WebSocket & G3.5 | `ws_cancel.agni`, `ws_frame.agni`, `ws_handshake.agni`, `ws_loopback.agni`, `ws_tls_h2.agni` | Cancel-safe `ws.recv()` preserves write half on H1 plain, H1 TLS, and H2 RFC 8441; `Close(1001)` received before client deadline (`weft/tests/m3_ws.agni` `STD_H1_CANCEL_KEEPS_WRITE_HALF = true`) |
| Client & shutdown | `client_cancel.agni`, `shutdown_latency.agni`, `poller.agni` | Blocking `Client` + `AsyncClient` parity; cancel wakes client await in <= 1 poll; shutdown latency within grace |

### 12.2 Quiet-window benchmark gate (`benchmarks/http/run.py`)

Run paired before/after comparisons on a quiet host (CPU utilization < 5% prior to run, pinning server threads via `--server-threads`, 3+ repeats) across `plaintext`, `json`, `echo64k`, and **`slow50ms` (~50 ms IO-bound / simulated DB sleep via `blocking::Pool` or async timer at ~10k concurrent connections)**:

| Metric / Workload | Acceptance Gate |
| --- | --- |
| CPU-bound throughput & latency (`plaintext`, `json` on H1 / H2 / H3) | **No regression** (`>= 0.98x` req/s and `<= 1.05x` p99 vs `http-perf.md` baseline: H1 >= 159k, H2 >= 300k, H3 >= 204k req/s) |
| IO-bound scale (`~50 ms` IO-bound @ `~10k` conns) | **Clear win** over old server (`max_connections = 256` cap removed): all 10k conns served concurrently without saturation/drops; p99 eliminates the old 2 ms handoff floor (`p99 <= 55 ms` on 50 ms workload) |
| OS thread count (@ `~10k` conns) | Flat at configured shard count (`~N_cores`, plus bounded `blocking::Pool` threads only when blocking work runs), down from hundreds/thousands |
| Server RSS (@ `~10k` idle & active conns) | Eliminates 2 MiB thread-stack scaling; RSS scales linearly with connection buffers + slab only (target competitive with Rust/hyper baseline) |
