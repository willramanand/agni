# Clynx Package Registry (`pkg.willram.dev`)

Cloudflare Worker control plane and web UI for the official Clynx package registry.

- **Control plane & API (`https://pkg.willram.dev`)**: Cloudflare Worker built with **Hono** and **Drizzle ORM** over **Cloudflare D1** (SQLite metadata, users, tokens, rate limits, audit log) and **Cloudflare R2** (`clynx-pkg-static`).
- **Static index & archives (`https://static.pkg.willram.dev`)**: R2 bucket serving Cargo-style sparse NDJSON indexes (`index/...`) and immutable `.tar.gz` archives (`archives/...`) directly off the read path.
- **Web UI (`web/`)**: **React 19** SPA (Vite, Tailwind CSS, React Router 7, TanStack Query, Clynx Design System) built into `web/dist/` and served via Cloudflare Workers Static Assets (`ASSETS` binding, `run_worker_first = true`).

Architecture spec: [docs/architecture/package-registry.md](../docs/architecture/package-registry.md).

## Prerequisites

- Node.js 20+ and npm
- Cloudflare account + Wrangler CLI (`npx wrangler login`) for remote migrations and deployment

## Setup

Install dependencies for both the Worker and the React SPA:

```bash
# Worker (from registry/)
npm install

# Web SPA (from registry/web/)
npm --prefix web install
```

Apply local D1 migrations before running locally:

```bash
npx wrangler d1 migrations apply clynx-registry --local
```

## Local Development

Run the Worker (default `http://127.0.0.1:8787`) and the Vite dev server (`http://localhost:5173`, proxying `/api`, `/auth`, `/config.json`, `/logo.png`, `/healthz` to `:8787`) in separate terminals:

```bash
# Terminal 1 — Worker + local D1/R2
npm run dev

# Terminal 2 — React 19 SPA with HMR
npm --prefix web run dev
```

For local CLI integration testing against `http://127.0.0.1:8787`, set `CLYNX_ALLOW_INSECURE_REGISTRY=1` when running `clynx`.

## Testing & Typecheck

```bash
# Worker unit + Miniflare D1/R2 integration tests
npm test
npm run typecheck

# Web SPA unit tests, typecheck, and production build
npm --prefix web test
npm --prefix web run typecheck
npm --prefix web run build
```

## Database Migrations (Drizzle + D1)

Schema definitions live in `src/schema.ts` and SQL migrations in `migrations/`.

```bash
# Generate a new SQL migration after editing src/schema.ts
npx drizzle-kit generate

# Apply migrations locally or to production D1
npx wrangler d1 migrations apply clynx-registry --local
npx wrangler d1 migrations apply clynx-registry --remote
```

## Required Worker Secrets

Configure production secrets via `npx wrangler secret put <NAME>`:

- `GITHUB_CLIENT_ID` — GitHub OAuth App client ID (`read:user` scope)
- `GITHUB_CLIENT_SECRET` — GitHub OAuth App client secret
- `COOKIE_SECRET` — HMAC secret for browser session cookies
- `CF_CACHE_PURGE_TOKEN` — (optional) Cloudflare API token for purging updated sparse index entries on `static.pkg.willram.dev`

## Deployment

Build the SPA first so `web/dist/` is up to date for Cloudflare Workers Static Assets, then deploy the Worker:

```bash
npm --prefix web run build
npx wrangler d1 migrations apply clynx-registry --remote
npx wrangler deploy
```
