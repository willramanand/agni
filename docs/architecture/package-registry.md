# G0.2 Package Registry Service & Client Integration (`package-registry`)

> Status — implemented. Reviewed at `6d5078379`.

> **Shipped:** Live at `https://pkg.willram.dev` (static index & archives at `https://static.pkg.willram.dev`). The Worker (`cairn/registry/`) runs **Hono + Drizzle ORM + D1 + R2** and serves a bundled **React 19 SPA** (`registry/web/`, Clynx Design System) via Cloudflare Workers Static Assets. See [registry/README.md](../../registry/README.md) for local dev, test, and deployment instructions.

> Architecture and implementation specification for `cairn` toolchain G0.2 (`clynx` public package registry on Cloudflare Workers + R2 + D1, sparse index, scoped API tokens, `clynx publish` / `yank` / `owner` / `login`, and integration with the G0.1 SemVer resolver and `clynx.lock`).
> Extends [tool-git-deps.md](tool-git-deps.md) (`src/git_source.{hpp,cpp}`, `src/project.{hpp,cpp}`, `src/project_main.cpp`).

---

## 1. Goals, Hosting Architecture & Domains

G0.2 delivers an official Clynx package registry without putting application compute or database queries on the dependency download hot path:

1. **API / Control Plane (`https://pkg.willram.dev`)**: Cloudflare Worker written in TypeScript (`cairn/registry/`) backed by Cloudflare D1 (SQLite) for package/version metadata, ownership, yanks, rate limits, audit logging, GitHub OAuth exchange, and SHA-256 hashed scoped API tokens.
2. **Static Index & Archive Plane (`https://static.pkg.willram.dev`)**: Cloudflare R2 bucket (`clynx-pkg-static`) exposed behind an R2 custom domain with CDN caching. The Worker writes Cargo-style sparse index files and immutable content-addressed `.tar.gz` archives into R2 on `publish` / `yank`, and stays **completely off the read/download path**.
3. **Configurable Registry URLs**: `https://pkg.willram.dev` is a default configuration value (`[registries]`), never baked into `clynx` as an unchangeable constant. Migrating later to a dedicated root domain requires only updating default configuration and serving a redirect + `config.json`.
4. **Lockfile Content Pinning**: Reuses the G0.1 SemVer 2.0.0 matcher (`src/git_source.{hpp,cpp}`) and extends `clynx.lock` (`format_version = 4`) to pin both `archive_sha256` (`.tar.gz` archive SHA-256) and `checksum` (`tree_checksum()` 64-hex BLAKE3 over unpacked regular files). A compromised registry or CDN cannot silently swap a previously locked package version.

### 1.1 Subproject & R2 Object Layout

```text
cairn/registry/                 # Cloudflare Worker (TypeScript + Hono + Drizzle ORM + Wrangler)
  wrangler.jsonc                # Worker routes, D1 binding DB, R2 binding STATIC_BUCKET, ASSETS SPA
  drizzle.config.ts             # Drizzle Kit config for D1 SQLite schema
  package.json                  # hono, drizzle-orm, @noble/hashes, smol-toml, vitest
  README.md                     # Local dev, test, and deploy workflow
  migrations/
    0001_init.sql               # D1 schema (users, tokens, packages, versions, owners, rate_limits, audit_log)
    0002_oauth_client_state.sql # OAuth client state table
  src/
    index.ts                    # Hono Worker entry + API/auth/web routing
    schema.ts                   # Drizzle ORM D1 schema definitions
    auth.ts                     # GitHub OAuth + Device Flow + PKCE code exchange + Bearer SHA-256 verification
    publish.ts                  # Package publish, yank/unyank, and archive persistence
    tar.ts                      # Bounded .tar.gz decompress + path/Windows/symlink checks
    blake3.ts                   # Deterministic tree_checksum() BLAKE3 implementation
    index_gen.ts                # D1 -> TS SemVer 2.0.0 sort + R2 head()/etagMatches CAS write
    semver.ts                   # SemVer 2.0.0 parser & comparator
    rate_limit.ts               # D1 fixed-window rate limiter
    validate.ts                 # Package name, manifest, and input validation
    web.ts                      # SPA browse/search/package-detail JSON API endpoints
    types.ts                    # Worker Env & domain types
  test/
    auth.test.ts                # OAuth, PKCE, Device Flow, scoped bearer token tests
    cli_parity.test.ts          # CLI/Worker hash and wire-format parity tests
    lifecycle.test.ts           # Yank, unyank, and owner lifecycle tests
    publish.test.ts             # @cloudflare/vitest-pool-workers Miniflare publish suite
    web.test.ts                 # Web browse/search API tests
  web/                          # React 19 SPA (Vite + Tailwind CSS + Clynx Design System)
```

R2 bucket `clynx-pkg-static` (`https://static.pkg.willram.dev`) object keys:

| Key Pattern | Content & Encoding | Cache Policy |
|---|---|---|
| `config.json` | Registry discovery JSON (`dl`, `api`, `auth_required`) | `public, max-age=300` |
| `index/1/<name>` | Sparse NDJSON index for 1-byte package names | `public, max-age=60, stale-while-revalidate=300` + cache purge on write |
| `index/2/<name>` | Sparse NDJSON index for 2-byte package names | Same as above |
| `index/3/<c1>/<name>` | Sparse NDJSON index for 3-byte package names | Same as above |
| `index/<c1c2>/<c3c4>/<name>` | Sparse NDJSON index for >=4-byte package names (`a-z0-9_-`) | Same as above |
| `archives/<name>/<version>/<sha256>.tar.gz` | Immutable gzip-compressed POSIX ustar tarball | `public, max-age=31536000, immutable` |

#### `config.json` Schema
```json
{
  "dl": "https://static.pkg.willram.dev/archives",
  "api": "https://pkg.willram.dev/api/v1",
  "index": "https://static.pkg.willram.dev/index"
}
```

#### Sparse Index Line Format (NDJSON, one JSON object per published version, sorted by ascending SemVer)
```json
{"name":"knot","vers":"0.1.0","deps":[{"name":"weft_core","req":"^0.2","features":[],"default_features":true}],"cksum":"<64-hex sha256>","tree_blake3":"<64-hex blake3>","features":{"default":[]},"yanked":false,"published_at":"2026-12-13T18:00:00Z"}
```

---

## 2. D1 SQLite Schema (`migrations/0001_init.sql`)

All mutable registry authority lives in D1:

```sql
PRAGMA foreign_keys = ON;

CREATE TABLE users (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    github_id INTEGER NOT NULL UNIQUE,
    github_login TEXT NOT NULL,
    display_name TEXT NOT NULL DEFAULT '',
    created_at TEXT NOT NULL,
    updated_at TEXT NOT NULL
);

CREATE TABLE tokens (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    user_id INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    name TEXT NOT NULL,
    token_prefix TEXT NOT NULL,           -- first 12 chars (`clynx_xxxxxx`) for display only
    token_hash TEXT NOT NULL UNIQUE,      -- lowercase hex SHA-256(raw_token); raw secret never stored
    scopes TEXT NOT NULL,                 -- sorted comma list: e.g. "owner,publish,yank"
    expires_at TEXT,                      -- nullable ISO-8601 UTC expiry
    last_used_at TEXT,
    revoked_at TEXT,
    created_at TEXT NOT NULL
);
CREATE INDEX idx_tokens_user ON tokens(user_id);

CREATE TABLE packages (
    name TEXT PRIMARY KEY,
    canonical_name TEXT NOT NULL UNIQUE,  -- e.g. '-' normalized to '_' (`foo-bar` == `foo_bar`)
    description TEXT NOT NULL DEFAULT '',
    repository TEXT NOT NULL DEFAULT '',
    license TEXT NOT NULL DEFAULT '',
    homepage TEXT NOT NULL DEFAULT '',
    created_by INTEGER NOT NULL REFERENCES users(id),
    created_at TEXT NOT NULL,
    updated_at TEXT NOT NULL
);

CREATE TABLE versions (
    package_name TEXT NOT NULL REFERENCES packages(name) ON DELETE RESTRICT,
    version TEXT NOT NULL,                -- canonical SemVer 2.0.0 string
    archive_sha256 TEXT NOT NULL,         -- 64-hex SHA-256 of exact .tar.gz bytes in R2
    tree_blake3 TEXT NOT NULL,            -- 64-hex BLAKE3 tree_checksum() of unpacked tree
    size_bytes INTEGER NOT NULL,
    yanked INTEGER NOT NULL DEFAULT 0 CHECK (yanked IN (0, 1)),
    yanked_reason TEXT NOT NULL DEFAULT '',
    yanked_at TEXT,
    manifest_json TEXT NOT NULL,
    deps_json TEXT NOT NULL,
    features_json TEXT NOT NULL,
    published_by INTEGER NOT NULL REFERENCES users(id),
    published_at TEXT NOT NULL,
    PRIMARY KEY (package_name, version)
);
CREATE INDEX idx_versions_pkg ON versions(package_name, published_at);

CREATE TABLE owners (
    package_name TEXT NOT NULL REFERENCES packages(name) ON DELETE CASCADE,
    user_id INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    role TEXT NOT NULL DEFAULT 'owner' CHECK (role IN ('owner')),
    added_by INTEGER NOT NULL REFERENCES users(id),
    added_at TEXT NOT NULL,
    PRIMARY KEY (package_name, user_id)
);
CREATE INDEX idx_owners_user ON owners(user_id);

CREATE TABLE oauth_states (
    state_hash TEXT PRIMARY KEY,          -- SHA-256(256-bit state)
    pkce_challenge TEXT NOT NULL,         -- S256 code challenge sent to CLI PKCE verifier binding
    loopback_port INTEGER,                -- non-null for `clynx login` localhost callback (1024..65535)
    expires_at INTEGER NOT NULL,          -- Unix seconds (TTL = 600s)
    consumed_at INTEGER
);

CREATE TABLE oauth_codes (
    code_hash TEXT PRIMARY KEY,           -- SHA-256(single-use 256-bit CLI exchange code)
    user_id INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    pkce_challenge TEXT NOT NULL,         -- S256 challenge copied from oauth_states
    loopback_port INTEGER NOT NULL,
    expires_at INTEGER NOT NULL,          -- short TTL = 60s
    consumed_at INTEGER
);

CREATE TABLE rate_limits (
    bucket_key TEXT PRIMARY KEY,          -- e.g. "pub:u:42:3600"
    window_start INTEGER NOT NULL,
    count INTEGER NOT NULL
);

CREATE TABLE audit_log (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    actor_user_id INTEGER REFERENCES users(id),
    token_id INTEGER REFERENCES tokens(id),
    action TEXT NOT NULL,                 -- token.create|token.revoke|pkg.publish|pkg.yank|pkg.unyank|owner.add|owner.remove
    package_name TEXT,
    version TEXT,
    detail_json TEXT NOT NULL DEFAULT '{}',
    ip_hash TEXT NOT NULL DEFAULT '',     -- keyed/truncated hash of client IP for abuse forensics
    created_at TEXT NOT NULL
);
CREATE INDEX idx_audit_pkg_time ON audit_log(package_name, created_at);
```

---

## 3. Authentication & Scoped API Tokens

1. **Identity Provider (GitHub OAuth, minimal `read:user` scope)**:
   - Worker registers one GitHub OAuth App (`https://pkg.willram.dev/auth/github/callback`) requesting **only `read:user`** (no email, org, or repo write permissions).
   - `GET /auth/github/start`: generates 256-bit random `state` + PKCE `S256` challenge, stores `SHA-256(state)` and optional loopback port (`127.0.0.1:<port>`) in `oauth_states` (`TTL = 600s`), redirects to `https://github.com/login/oauth/authorize`.
   - `GET /auth/github/callback`: atomically marks `oauth_states` consumed (`consumed_at IS NULL AND expires_at > now`), rejects reused/expired states with `400`, exchanges code with GitHub, fetches `https://api.github.com/user` (keyed off immutable numeric `id`, refreshing `github_login`), upserts `users`.
   - **Browser vs CLI Login (No Bearer Tokens in URLs)**:
     - **Browser session**: sets a short-lived HMAC-signed `HttpOnly; Secure; SameSite=Lax` OAuth session cookie plus CSRF double-submit token so users can manage/mint tokens in browser UI with strict CSP + `escape_js_string`-equivalent escaping.
     - **`clynx login` (loopback PKCE)**: NEVER puts `?token=` in any redirect URL (preventing exposure in browser history, proxy logs, and localhost capture). Instead, `/auth/github/callback` inserts a single-use 60-second exchange code into `oauth_codes` bound to `(pkce_challenge, loopback_port)` and redirects to `http://127.0.0.1:<port>/callback?code=<opaque>&state=<state>`. CLI verifies `state` and calls **`POST /api/v1/auth/exchange`** over HTTPS TLS with `{ code, code_verifier, loopback_port, token_name, scopes }`; the Worker atomically consumes `oauth_codes`, verifies `SHA-256(code_verifier) == pkce_challenge`, mints the scoped bearer token, and returns it once in the `no-store` JSON body.
     - **Headless / SSH (`clynx login --device`)**: supports **GitHub Device Flow** (`POST /api/v1/auth/device/start` -> user completes GitHub user-code verification -> `POST /api/v1/auth/device/poll` returns scoped token once over TLS) as well as `clynx login --token` reading a pre-minted token from stdin/prompt.
2. **Bearer Token Format, Privilege Boundaries & Storage**:
   - Raw token: `clynx_` + `Base64URL-nopad(32 OS-random bytes)` (total length 49 chars).
   - Worker receives `Authorization: Bearer <token>`, verifies length/prefix, hashes via WebCrypto `SHA-256`, queries `tokens` (`token_hash = ? AND revoked_at IS NULL AND (expires_at IS NULL OR expires_at > now)`), updates `last_used_at` (throttled), and authorizes required scopes:
     - `publish`: upload new `(name, version)` via `PUT /api/v1/packages/<name>/<version>`.
     - `yank`: toggle yank state via `POST /api/v1/packages/<name>/<version>/{yank,unyank}`.
     - `owner`: add/remove package co-owners (`POST/DELETE /api/v1/packages/<name>/owners`).
     - **No bearer-token mint escalation**: `POST /api/v1/tokens` and `GET /api/v1/tokens` require an active **CSRF-protected interactive OAuth session cookie** (or completing `POST /api/v1/auth/exchange` / Device Flow) — **bearer API tokens (`clynx_...`) are strictly forbidden (`403`) from minting or listing tokens**, preventing scope/TTL escalation if a scoped token leaks. (`DELETE /api/v1/tokens/:id` permits an OAuth session OR self-revocation of the caller's own presented token hash.)
3. **Client Credential Storage**:
   - Stored in `<config_dir>/credentials.toml` (`%APPDATA%\clynx\credentials.toml` on Windows; `$XDG_CONFIG_HOME/clynx/credentials.toml` or `~/.config/clynx/credentials.toml` on POSIX; overridden by `$CLYNX_HOME/credentials.toml`).
   - File permissions enforced strictly (`0600` on POSIX, owner-only ACL via `SetNamedSecurityInfoW` / explicit DACL on Windows; refusal with `PKG0003` if existing file is group/world-readable on POSIX).
   - Supports CI override via `CLYNX_REGISTRY_TOKEN` environment variable (stripped before child processes; never logged).

```toml
# <config_dir>/credentials.toml
[registries."https://pkg.willram.dev"]
token = "clynx_..."
```

---

## 4. Publish, Archive Validation, Rate Limits & Yank Protocol

### 4.1 Worker API Endpoints

| Method & Path | Scope / Auth | Behavior |
|---|---|---|
| `POST /api/v1/auth/exchange` | Single-use PKCE `code` + `code_verifier` | Exchanges CLI loopback code for one scoped bearer token (`Cache-Control: no-store`). |
| `POST /api/v1/auth/device/start` & `poll` | GitHub Device Flow | Headless/SSH CLI login returning one scoped bearer token upon user approval. |
| `GET /api/v1/whoami` | Any valid bearer token | Returns `{ "github_login", "scopes", "expires_at" }`. |
| `POST /api/v1/tokens` | CSRF-protected OAuth session ONLY | Mints new scoped token (`name`, `scopes`, optional `ttl_days`); bearer tokens `403`; returns raw token once. |
| `GET /api/v1/tokens` | CSRF-protected OAuth session ONLY | Lists `id`, `name`, `token_prefix`, `scopes`, `expires_at`, `last_used_at`, `revoked_at`. |
| `DELETE /api/v1/tokens/:id` | OAuth session OR caller's own token | Sets `revoked_at = now` and writes `audit_log`. |
| `PUT /api/v1/packages/:name/:version` | `publish` scope + (`new package` OR existing `owner`) | Validates tarball + manifest, stores immutable R2 archive, inserts D1 version, updates R2 sparse index, writes `audit_log`. |
| `POST /api/v1/packages/:name/:version/yank` | `yank` scope + package `owner` | Sets `yanked = 1` (optional `reason`), regenerates R2 sparse index. `404` if unknown. |
| `POST /api/v1/packages/:name/:version/unyank` | `yank` scope + package `owner` | Sets `yanked = 0`, clears `yanked_reason`, regenerates R2 sparse index. |
| `GET /api/v1/packages/:name/owners` | Public or token | Lists `{ github_login, added_at }`. |
| `POST /api/v1/packages/:name/owners` | `owner` scope + existing `owner` | Adds `github_login` (must already exist in `users`) to `owners`. |
| `DELETE /api/v1/packages/:name/owners/:login` | `owner` scope + existing `owner` | Removes owner; refuses (`400`) removing the last remaining owner. |

### 4.2 Server-Side Validation & Security Boundaries (`PUT /api/v1/packages/:name/:version`)

All uploaded payloads are untrusted:

1. **Package Name & Version**:
   - Name: `1..=64` ASCII bytes matching `^[a-z][a-z0-9_-]*$`, cannot end with `-` or `_`, cannot contain `--` or `__`, and cannot equal reserved identifiers (`std`, `core`, `c`, `main`, `test`, `clynx`, `crux`). Rejects `foo-bar` / `foo_bar` typosquatting cleanly at the database level via `canonical_name TEXT NOT NULL UNIQUE` (`canonical_name = name.replace('-', '_')`) on `packages` (`409` if canonical collision with a package owned by a different user).
   - Version: strict SemVer 2.0.0 (`X.Y.Z` or `X.Y.Z-pre`, no `+build` metadata disambiguation ambiguity). Existing `(name, version)` returns `409 Conflict` unconditionally — **versions are strictly immutable, even after yank**.
2. **Body & Decompression Bounds**:
   - Reject `Content-Length` or streamed body `> 10 MiB` (`10 * 1024 * 1024`) with `413 Payload Too Large`.
   - Stream gunzip with bounded output `<= 64 MiB` (`64 * 1024 * 1024`), max entries `<= 4096`, max single regular file `<= 16 MiB` (prevents gzip decompression bombs inside the Worker isolate).
3. **Tar Entry Security Rules**:
   - Accept **only** POSIX ustar regular files (`'0'` / `'\0'`) and directories (`'5'`); optionally allow PAX extended headers (`'x'`) strictly bounded to `<= 8 KiB` for UTF-8 path/size overrides and reject PAX global headers (`'g'`), symlinks (`'2'`), hardlinks (`'1'`), device nodes, FIFOs, and sparse extensions.
   - Normalize and validate every entry path: relative non-empty POSIX path, no leading `/` or `./` prefix escape, no `\`, no `:`, no `..` segment, no control bytes, no NUL, no trailing dot `.` or trailing space `' '` on any segment, **reject Windows reserved device names** across every segment stem (case-insensitive, stripping optional extension: `CON`, `PRN`, `AUX`, `NUL`, `COM1`..`COM9`, `LPT1`..`LPT9`), and case-insensitive duplicate path check (prevents cross-platform extraction collisions).
   - Reject forbidden paths inside published tarballs (`.git/`, `.clynx/`, `.crux/`, `.env*`).
4. **Manifest Verification**:
   - Archive MUST contain root `clynx.toml` (`<= 256 KiB`).
   - Parsed `[package].name` and `[package].version` MUST match `:name` and `:version` route params.
   - All dependencies in `[dependencies]` MUST reference registry dependencies (`foo = "^1.2"` or `{ version = "...", registry = ... }`) — **reject local `path = ...` or `git = ...` dependencies** in published registry packages (`400 Bad Request`, keeping published transitive graphs self-contained and auditable, matching Cargo/crates.io rules).
5. **Cryptographic Digests & Atomic Commit Sequence**:
   - Compute `archive_sha256` over raw uploaded `.tar.gz` bytes (verify against optional `X-Archive-Sha256` client header) and deterministic `tree_blake3` using **exact `tree_checksum()` framing matching `src/git_source.cpp:508`** (`"crux-git-tree-1\n"` prefix, followed in sorted UTF-8 `name` order by `name + "\0" + decimal_size + "\0" + file_bytes` hashed with BLAKE3).
   - Store content-addressed archive at `archives/<name>/<version>/<sha256>.tar.gz` **without failing on idempotent same-SHA256 re-puts** (`onlyIf` unnecessary because identical `(name, version, sha256)` bytes are identical; true immutability is enforced atomically in D1!).
   - D1 batch transaction inserts `packages` (if new, checking `canonical_name`), `owners` (if new), `versions` (`PRIMARY KEY (package_name, version)` returning `409 Conflict` on duplicate version), and `audit_log`. If D1 fails with a non-conflict error after uploading a fresh archive object that no committed row references, delete the orphaned R2 archive object cleanly so retries never leak or deadlock.
   - Fetch all `versions` rows for `<name>`, **sort ascending in TypeScript using full SemVer 2.0.0 comparator** (matching `SemVer::operator<` in `src/git_source.hpp` so `1.0.0-alpha.1 < 1.0.0`, unlike naive SQL text sort), render the NDJSON index, and write `index/<prefix>/<name>` to R2 using a **`head()` + `onlyIf: { etagMatches }` (or `etagDoesNotMatch: '*'` on first creation) CAS retry loop** (re-reading D1 on `412` conflict so concurrent publishes/yanks never drop lines), then call Cloudflare Cache Purge API on `https://static.pkg.willram.dev/index/<prefix>/<name>`.
   - Rate limits enforced in D1 (`rate_limits` fixed window): e.g. `10 publishes / hour` per user, `3 new package creations / day` per user, `60 yanks / hour`, `20 auth exchanges / 10 min` per IP hash -> `429 Too Many Requests` with `Retry-After`.

---

## 5. `clynx` CLI, Resolver & Lockfile Integration

### 5.1 Configuration (`[registries]`)

User config (`<config_dir>/config.toml`) and optional project override (`.clynx/config.toml`) declare registries; `clynx` ships an in-memory default table pointing `default` at `"https://pkg.willram.dev"` when no config file overrides it:

```toml
# <config_dir>/config.toml (optional override)
[registries]
default = "https://pkg.willram.dev"

[registries.corp]
api = "https://pkg.internal.corp/api/v1"
index = "https://static.pkg.internal.corp/index"
dl = "https://static.pkg.internal.corp/archives"
```

CLI overrides: `--registry <name-or-https-url>` (accepted on `login`, `logout`, `add`, `publish`, `yank`, `owner`). URLs must satisfy `valid_git_url`-grade HTTPS validation (`https://`, clean host, no whitespace/fragments/`@`, or `http://127.0.0.1:<port>` permitted **only** when `CLYNX_ALLOW_INSECURE_REGISTRY=1` for local Miniflare/integration tests).

### 5.2 Manifest Syntax & Resolver Integration (`src/project.{hpp,cpp}`, `src/git_source.{hpp,cpp}`)

`[dependencies]` extends `Dependency` (`src/project.hpp`) alongside `path` and `git`:

```toml
[dependencies]
knot = "^0.1"
loom = { version = "^0.1.0", features = ["host"] }
internal_auth = { version = "~1.4.2", registry = "corp" }
```

- **Mutual exclusivity**: A dependency entry specifies at most one source kind: local `path`, `{ git = ... }`, or registry (`foo = "<req>"` / `{ version = "<req>", registry = ... }`). Mixing `git` or `path` with `registry` fails `PKG0001`.
- **Sparse Index Resolution (`clynx fetch`, `build`, `check`, `add`, `update`)**:
  - Client fetches `<index_base>/<prefix>/<name>` over HTTPS (libcurl / OS TLS stack in host `cairn` driver), storing `ETag` + cached index file under `<cache_root>/registry/<registry_id>/index/<prefix>/<name>`.
  - Conditional `If-None-Match: "<etag>"` avoids re-downloading unchanged index entries (`304 Not Modified`). `--offline` reads strictly from warm local index + archive cache (failing `PKG0002` on cold miss).
  - Reuses G0.1's `parse_semver` and `semver_req_matches` (`src/git_source.hpp`) across the entire dependency graph: intersects all compatible `version` constraints for the same `(registry, package_name)` and picks the highest **non-yanked** matching SemVer release. Incompatible constraints fail with `PKG0001` naming both requirers (matching `tool-git-deps.md` §3.3).
  - Version preference when a package already appears in `clynx.lock`: plain builds (`fetch`/`build`/`check`/`test`) use the locked exact version without hitting the registry index, even if a newer version exists or the locked version was later yanked (printing a non-fatal warning on `--locked` or `update` if cached index notes `yanked = true`).

### 5.3 Lockfile Schema (`format_version = 4`) & Verification

`clynx.lock` (`format_version = 4`; format-3 lockfiles without registry entries upgrade cleanly or prompt `clynx fetch` cleanly):

- **Top-level lock root** (`src/project.cpp` `locked_graph`): keeps `root = "p_<64-hex>"` for single-package projects (or `members = [ "p_...", ... ]` for multi-package workspaces).
- **Package identity (`id`)**: matches `src/project.cpp`:
  - Registry package: `"p_" + lock_fingerprint(name + "\n" + version + "\n" + "registry+" + canonical_registry_url + "#" + archive_sha256)` (`64`-hex BLAKE3 digest).
  - Existing `git` (`"git+" + url + "#" + rev + subdir`) and local `path` formulas stay unchanged.

```toml
format_version = 4
root = "p_1a2b3c4d5e6f708192a3b4c5d6e7f8091a2b3c4d5e6f708192a3b4c5d6e7f809"

[[packages]]
id = "p_1a2b3c4d5e6f708192a3b4c5d6e7f8091a2b3c4d5e6f708192a3b4c5d6e7f809"
name = "my_app"
version = "0.1.0"
source = "path"
path = "."
declaration = "<64-hex>"
dependencies = { knot = "p_9f8e7d6c5b4a392817263544536271809f8e7d6c5b4a39281726354453627180" }

[[packages]]
id = "p_9f8e7d6c5b4a392817263544536271809f8e7d6c5b4a39281726354453627180"
name = "knot"
version = "0.1.0"
source = "registry"
registry = "https://pkg.willram.dev"
archive_sha256 = "<64-hex SHA-256 of .tar.gz>"
checksum = "<64-hex BLAKE3 tree_checksum>"
declaration = "<64-hex>"
dependencies = { }
```

**Verification Pipeline (Zero Trust Against Registry/CDN)**:
1. Download `<dl>/<name>/<version>/<archive_sha256>.tar.gz` (bounded `<= 10 MiB` compressed).
2. Verify `SHA-256(downloaded_bytes) == expected archive_sha256` (`PKG0007` on mismatch before writing cache).
3. Extract `.tar.gz` into staging dir inside `<cache_root>/registry/<registry_id>/src/<name>-<version>-<archive_sha256_prefix>/` reusing the strict confinement checks from `src/git_source.cpp` (regular files & dirs only, no symlinks/junctions/`..`/backslash/drive/case-duplicates, total unpacked size `<= 64 MiB`).
4. Run `tree_checksum(staging_dir)` and verify `== locked checksum` (`PKG0007` on mismatch; note: for fresh unpinned resolution where index provides `tree_blake3`, client verifies `tree_checksum == index_line.tree_blake3` too!).
5. Atomically rename staging directory into final cache location.

### 5.4 New CLI Commands (`src/project_main.cpp`)

```text
clynx login [--registry R] [--device | --token]
clynx logout [--registry R]
clynx add <ALIAS> [<VERSION_REQ>] [--registry R]
clynx publish [--dry-run] [--allow-dirty] [--registry R]
clynx yank [--undo] <PKG>@<VER> [--registry R]
clynx owner (--add <LOGIN> | --remove <LOGIN> | --list) <PKG> [--registry R]
```

- **`clynx publish`**:
  1. Validates manifest (`[package].{name,version,description,license}`), checks no `path`/`git` dependencies, checks clean VCS worktree unless `--allow-dirty` (ignored files skipped).
  2. Packs deterministic `.tar.gz` (sorted paths, zeroed mtime/uid/gid, stripping `.clynx/`, `.crux/`, `.git/`, `build*/`, `.env*`, symlinks refused `PKG0001`).
  3. Under `--dry-run`: prints packed file list, compressed/uncompressed byte counts, `archive_sha256`, and `tree_checksum`, and exits `0` without touching network.
  4. Otherwise uploads `PUT /api/v1/packages/<name>/<version>` with stored bearer token and prints concise publish confirmation.

---

## 6. Verification Plan & Deployment Gate

1. **Worker Unit & Integration Suite (`cairn/registry/`)**:
   - Miniflare (`@cloudflare/vitest-pool-workers`) suite driving real D1 SQLite migrations + R2 mock bucket covering:
     - GitHub OAuth `state` single-use consumption + CSRF mismatch rejection; scoped bearer token SHA-256 verification, expiry, revocation, and scope denial (`403`).
     - Publish validation: valid publish -> D1 rows + immutable R2 archive + sorted sparse index JSONL; duplicate `(name, version)` -> `409 Conflict`; symlinks / `..` traversal / case-collision / oversized body / zip-bomb -> `400`/`413`; `path`/`git` dependency in manifest -> `400`; rate-limit exhaustion -> `429`.
     - Concurrent publish index regeneration preserving all versions without dropped lines.
     - `yank` / `unyank` keeping R2 archive intact while toggling `"yanked": true|false` in sparse index; `owners` add/remove + last-owner deletion refusal.
2. **Client & End-to-End CTest (`tests/test_registry.py`)**:
   - Local HTTP test harness in Python (`127.0.0.1:<port>` with `CLYNX_ALLOW_INSECURE_REGISTRY=1` and isolated `CLYNX_HOME` + `CLYNX_CONFIG_DIR`) exercising:
     - `clynx publish --dry-run` deterministic packing + rejection of `.git`/symlinks/`path` deps.
     - Full `clynx login --token`, `publish`, `add`, `fetch`, `build`, `update`, `--locked`, `--offline`, `ETag` `304` caching, `yank`/`unyank` behavior, and archive `archive_sha256` / `checksum` tampering failure (`PKG0007`).
     - Multi-package SemVer graph intersection and conflict diagnostics (`PKG0001`).
     - Local end-to-end smoke check against `wrangler dev` when Wrangler is installed.
3. **Production Deployment Gate (Requires Explicit User Confirmation)**:
   - Interactive user login (`wrangler login`), provisioning Cloudflare D1 DB (`wrangler d1 create clynx-pkg-db`), R2 bucket (`wrangler r2 bucket create clynx-pkg-static`) + custom domain DNS for `pkg.willram.dev` & `static.pkg.willram.dev`, and setting secrets (`GITHUB_CLIENT_ID`, `GITHUB_CLIENT_SECRET`, `COOKIE_SECRET`, `CF_CACHE_PURGE_TOKEN`).
   - Production deployment (`wrangler deploy`) MUST pause and request explicit user confirmation before executing against live Cloudflare resources.
