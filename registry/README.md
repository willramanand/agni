# Agni Package Registry (`pkg.agnilang.org`)

Cloudflare Worker control plane and web UI for the official Agni package registry.

- **Control plane & API (`https://pkg.agnilang.org`)**: Cloudflare Worker built with **Hono** and **Drizzle ORM** over **Cloudflare D1** (SQLite metadata, users, tokens, rate limits, audit log) and **Cloudflare R2** (`agni-pkg-static`).
- **Static index & archives (`https://static.pkg.agnilang.org`)**: R2 bucket serving Cargo-style sparse NDJSON indexes (`index/...`) and immutable `.tar.gz` archives (`archives/...`) directly off the read path.
- **Web UI (`web/`)**: **React 19** SPA (Vite, Tailwind CSS, React Router 7, TanStack Query, Agni Design System) built into `web/dist/` and served via Cloudflare Workers Static Assets (`ASSETS` binding, explicit non-static `run_worker_first` routes so `/assets/*` serves directly).

Architecture spec: [docs/architecture/package-registry.md](../docs/architecture/package-registry.md).

## Use the registry

[Install Agni](https://agnilang.org/install) and open a project directory containing `agni.toml`.
Public packages need no login. For example, with Agni 0.6.0 you can add [knot](https://pkg.agnilang.org/packages/knot).

```sh
agni --version
agni add knot
agni build --locked
```

To request a particular release, use `agni add knot@0.3.0` in place of `agni add knot`.
Review the resulting `agni.toml` and `agni.lock` together. The [toolchain guide](https://agnilang.org/docs/02-toolchain)
covers project creation, dependency updates and offline builds.

## Publish a package

Run `agni publish --dry-run` in your package directory and review the files and version.
Sign in with `agni login` in a browser or `agni login --device` on a machine without one.
Run `agni publish` when you are ready to upload the release. For CI, supply a scoped
`AGNI_REGISTRY_TOKEN` through your CI secret store. See `agni yank --help` for withdrawal and restore syntax.

Include a top-level `README.md` in the package. Use Markdown links to headings for navigation.
For source files and images, use permanent HTTPS URLs to the matching release. Official package
links use the `packages-vVERSION` tag in [agni-packages](https://github.com/willramanand/agni-packages).
Use `agni add` in examples for registry consumers. Relative filesystem dependencies require a local checkout.

## Develop the registry

Use Node.js 22.19.0+ or a newer supported LTS with npm. Run the following from `registry/`.
A Cloudflare account and Wrangler login are only needed for remote operations.

```sh
npm ci
npm --prefix web ci
```

Apply local D1 migrations before running locally:

```bash
npx wrangler d1 migrations apply agni-registry --local
```

## Local Development

Run the Worker (default `http://127.0.0.1:8787`) and the Vite dev server (`http://localhost:5173`, proxying `/api`, `/auth`, `/config.json`, `/logo.png`, `/healthz` to `:8787`) in separate terminals:

```bash
# Terminal 1 — Worker + local D1/R2
npm run dev

# Terminal 2 — React 19 SPA with HMR
npm --prefix web run dev
```

For local CLI integration tests, select `--registry http://127.0.0.1:8787` on the command
and set `AGNI_ALLOW_INSECURE_REGISTRY=1` only for that process. The environment variable
permits local HTTP and does not select a registry.

## Testing & Typecheck

```bash
# Build the frontend before exercising the Worker with its ASSETS binding.
npm run typecheck
npm --prefix web test
npm --prefix web run typecheck
npm --prefix web run build
npm test
npx --no-install wrangler versions upload --dry-run --keep-vars
```

## Database Migrations (Drizzle + D1)

Schema definitions live in `src/schema.ts` and SQL migrations in `migrations/`.

```bash
# Generate a new SQL migration after editing src/schema.ts
npx drizzle-kit generate

# Apply migrations locally or to production D1
npx wrangler d1 migrations apply agni-registry --local
npx wrangler d1 migrations apply agni-registry --remote
```

## Required Worker Secrets

Configure production secrets via `npx wrangler secret put <NAME>`:

- `GITHUB_CLIENT_ID` — GitHub OAuth App client ID (`read:user` scope)
- `GITHUB_CLIENT_SECRET` — GitHub OAuth App client secret
- `SESSION_SECRET` — HMAC secret for browser session cookies
- `CF_CACHE_PURGE_TOKEN` — (optional) Cloudflare API token for purging updated sparse index entries on `static.pkg.agnilang.org`

## Deployment

The [site workflow](../.github/workflows/web.yml) tests the Worker against local D1 and R2 fixtures and the built SPA. A green push to main deploys both Workers from the checked assets. Review [release operations](../docs/releases.md) for the manual retry and required configuration.

For a manual deployment, repeat the checks above. Upload the tested Worker and its assets, then use the version ID printed by Wrangler.

```sh
npx --no-install wrangler versions upload --keep-vars
npx --no-install wrangler versions deploy "$VERSION_ID@100%" --yes
```

Use the migration process separately when a schema change requires it. Website deployments keep the current domain and database bindings.
