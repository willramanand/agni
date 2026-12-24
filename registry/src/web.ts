import { count } from "drizzle-orm";
import type { Context } from "hono";
import type { ExactReleaseDetail, PackageDetail, PackageSummary } from "./publish.js";
import { queryExactReleaseDetail, queryPackageDetail, queryPackages } from "./publish.js";
import { createDb, packages, versions } from "./schema.js";
import type { AppEnv, Env } from "./types.js";
import { computeWeakEtag, escapeHtml, htmlResponse, HttpError, matchesIfNoneMatch } from "./types.js";

const WEB_CSP =
  "default-src 'self'; img-src 'self' data:; style-src 'unsafe-inline'; base-uri 'none'; form-action 'self'";

const LOGO_CACHE_CONTROL = "public, max-age=86400";

function getDefaultCache(): Cache | null {
  try {
    const g = globalThis as unknown as { caches?: { default?: Cache } };
    return g.caches?.default ?? null;
  } catch {
    return null;
  }
}

const FALLBACK_LOGO_SVG = `<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64" width="64" height="64" fill="none">
  <defs>
    <linearGradient id="agni-fire" x1="32" y1="6" x2="32" y2="56" gradientUnits="userSpaceOnUse">
      <stop offset="0%" stop-color="#FFB800"/>
      <stop offset="50%" stop-color="#FF6B00"/>
      <stop offset="100%" stop-color="#DC2626"/>
    </linearGradient>
  </defs>
  <rect width="64" height="64" rx="14" fill="#171717"/>
  <path d="M33 8c4 9 9 14 9 24a10 10 0 0 1-20 0c0-7 5-13 11-24Z" fill="url(#agni-fire)"/>
  <path d="M16 38l16 7 16-7v14l-16 7-16-7V38Z" fill="#262626" stroke="#FAFAFA" stroke-width="2" stroke-linejoin="round"/>
</svg>`;

let fallbackLogoEtagPromise: Promise<string> | null = null;
function getFallbackLogoEtag(): Promise<string> {
  if (!fallbackLogoEtagPromise) {
    fallbackLogoEtagPromise = computeWeakEtag(FALLBACK_LOGO_SVG);
  }
  return fallbackLogoEtagPromise;
}

/** Serves the Agni logo from edge cache, ASSETS (image only), R2, or inline SVG fallback. */
export async function handleLogoPng(env: Env, request?: Request | undefined): Promise<Response> {
  const apiBase = env.API_BASE_URL.replace(/\/+$/, "");
  const cache = getDefaultCache();
  const cacheKey = new Request(`${apiBase}/logo.png`, { method: "GET" });

  if (cache) {
    const cached = await cache.match(cacheKey).catch(() => undefined);
    if (cached) {
      const cachedEtag = cached.headers.get("etag");
      if (request && cachedEtag && matchesIfNoneMatch(request, cachedEtag)) {
        return new Response(null, {
          status: 304,
          headers: {
            etag: cachedEtag,
            "cache-control": LOGO_CACHE_CONTROL,
            "x-content-type-options": "nosniff",
          },
        });
      }
      return cached;
    }
  }

  if (env.ASSETS) {
    const reqPath = request ? new URL(request.url).pathname : "/logo.png";
    if (reqPath === "/logo.png" || reqPath === "/favicon.ico") {
      const assetResp = await env.ASSETS.fetch(new Request(`${apiBase}${reqPath}`, { method: "GET" })).catch(
        () => null,
      );
      const ct = (assetResp?.headers.get("content-type") ?? "").toLowerCase();
      if (assetResp && assetResp.ok && ct.startsWith("image/")) {
        const bytes = new Uint8Array(await assetResp.arrayBuffer());
        const etag = await computeWeakEtag(bytes);
        const resp = new Response(bytes, {
          status: 200,
          headers: {
            "content-type": assetResp.headers.get("content-type") ?? "image/png",
            "cache-control": LOGO_CACHE_CONTROL,
            etag,
            "x-content-type-options": "nosniff",
          },
        });
        if (cache) {
          await cache.put(cacheKey, resp.clone()).catch(() => undefined);
        }
        if (request && matchesIfNoneMatch(request, etag)) {
          return new Response(null, {
            status: 304,
            headers: {
              etag,
              "cache-control": LOGO_CACHE_CONTROL,
              "x-content-type-options": "nosniff",
            },
          });
        }
        return resp;
      }
    }
  }

  const obj = await env.STATIC_BUCKET.get("assets/agni-logo.png");
  if (obj !== null) {
    const bytes = new Uint8Array(await obj.arrayBuffer());
    const etag = await computeWeakEtag(bytes);
    const resp = new Response(bytes, {
      status: 200,
      headers: {
        "content-type": "image/png",
        "cache-control": LOGO_CACHE_CONTROL,
        etag,
        "x-content-type-options": "nosniff",
      },
    });
    if (cache) {
      await cache.put(cacheKey, resp.clone()).catch(() => undefined);
    }
    if (request && matchesIfNoneMatch(request, etag)) {
      return new Response(null, {
        status: 304,
        headers: {
          etag,
          "cache-control": LOGO_CACHE_CONTROL,
          "x-content-type-options": "nosniff",
        },
      });
    }
    return resp;
  }

  const etag = await getFallbackLogoEtag();
  const fallbackResp = new Response(FALLBACK_LOGO_SVG, {
    status: 200,
    headers: {
      "content-type": "image/svg+xml; charset=utf-8",
      "content-security-policy": "sandbox",
      "cache-control": LOGO_CACHE_CONTROL,
      etag,
      "x-content-type-options": "nosniff",
    },
  });
  if (cache) {
    await cache.put(cacheKey, fallbackResp.clone()).catch(() => undefined);
  }
  if (request && matchesIfNoneMatch(request, etag)) {
    return new Response(null, {
      status: 304,
      headers: {
        etag,
        "cache-control": LOGO_CACHE_CONTROL,
        "x-content-type-options": "nosniff",
      },
    });
  }
  return fallbackResp;
}

const APP_JS = `(() => {
  const input = document.getElementById("pkg-search");
  const grid = document.getElementById("pkg-grid");
  const countEl = document.getElementById("pkg-count");
  let timer = null;

  function renderPackages(items) {
    if (!grid) return;
    grid.replaceChildren();
    if (countEl) {
      countEl.textContent = String(items.length);
    }
    if (items.length === 0) {
      const empty = document.createElement("div");
      empty.className = "empty-state";
      empty.textContent = "No matching packages found.";
      grid.appendChild(empty);
      return;
    }
    for (const pkg of items) {
      const card = document.createElement("a");
      card.className = "pkg-card";
      card.href = "/packages/" + encodeURIComponent(pkg.name);

      const top = document.createElement("div");
      top.className = "pkg-card-head";
      const title = document.createElement("span");
      title.className = "pkg-name";
      title.textContent = pkg.name;
      top.appendChild(title);
      if (pkg.license) {
        const badge = document.createElement("span");
        badge.className = "badge";
        badge.textContent = pkg.license;
        top.appendChild(badge);
      }

      const desc = document.createElement("p");
      desc.className = "pkg-desc";
      desc.textContent = pkg.description || "No description provided.";

      const meta = document.createElement("div");
      meta.className = "pkg-meta";
      const cmd = document.createElement("code");
      cmd.textContent = "agni add " + pkg.name;
      const date = document.createElement("span");
      date.textContent = (pkg.updated_at || "").slice(0, 10);
      meta.appendChild(cmd);
      meta.appendChild(date);

      card.appendChild(top);
      card.appendChild(desc);
      card.appendChild(meta);
      grid.appendChild(card);
    }
  }

  if (input) {
    input.addEventListener("input", () => {
      if (timer) clearTimeout(timer);
      const q = input.value.trim();
      timer = setTimeout(async () => {
        try {
          const resp = await fetch("/api/v1/packages?limit=24&q=" + encodeURIComponent(q));
          if (!resp.ok) return;
          const data = await resp.json();
          if (Array.isArray(data.packages)) {
            renderPackages(data.packages);
          }
        } catch {
          // Keep current SSR results on transient fetch errors.
        }
      }, 150);
    });
  }

  for (const btn of document.querySelectorAll(".copy-btn")) {
    btn.addEventListener("click", async () => {
      const text = btn.getAttribute("data-copy") || "";
      if (!text || !navigator.clipboard) return;
      try {
        await navigator.clipboard.writeText(text);
        const prev = btn.textContent;
        btn.textContent = "Copied";
        setTimeout(() => {
          btn.textContent = prev;
        }, 1400);
      } catch {
        // Clipboard permission denied.
      }
    });
  }
})();
`;

export function handleAppJs(): Response {
  return new Response(APP_JS, {
    status: 200,
    headers: {
      "content-type": "application/javascript; charset=utf-8",
      "cache-control": "public, max-age=300",
      "x-content-type-options": "nosniff",
    },
  });
}

function safeHttpUrl(raw: string): string | null {
  const trimmed = raw.trim();
  if (!trimmed) return null;
  try {
    const parsed = new URL(trimmed);
    if (parsed.protocol === "https:" || parsed.protocol === "http:") {
      return parsed.toString();
    }
  } catch {
    return null;
  }
  return null;
}

function formatBytes(n: number): string {
  if (n < 1024) return `${n} B`;
  if (n < 1024 * 1024) return `${(n / 1024).toFixed(1)} KiB`;
  return `${(n / (1024 * 1024)).toFixed(2)} MiB`;
}

function renderLayout(title: string, bodyHtml: string): string {
  return `<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>${escapeHtml(title)}</title>
<link rel="icon" href="/favicon.ico">
<style>
  :root {
    color-scheme: dark;
    --bg: #171717;
    --bg-elev: #262626;
    --bg-card: #262626;
    --border: rgba(163, 163, 163, 0.22);
    --border-hover: rgba(249, 115, 22, 0.65);
    --text: #FAFAFA;
    --muted: #A3A3A3;
    --gold: #FFB800;
    --orange: #FB923C;
    --crimson: #DC2626;
    --danger: #F43F5E;
    --danger-bg: rgba(244, 63, 94, 0.14);
  }
  * { box-sizing: border-box; }
  body {
    margin: 0;
    min-height: 100vh;
    font-family: ui-sans-serif, system-ui, -apple-system, Segoe UI, Roboto, sans-serif;
    background:
      radial-gradient(circle at 15% 0%, rgba(255, 184, 0, 0.14), transparent 42%),
      radial-gradient(circle at 85% 10%, rgba(220, 38, 38, 0.14), transparent 40%),
      var(--bg);
    color: var(--text);
    line-height: 1.5;
  }
  a { color: var(--orange); text-decoration: none; }
  a:hover { text-decoration: underline; }
  code, pre {
    font-family: ui-monospace, SFMono-Regular, Menlo, Monaco, Consolas, monospace;
  }
  .wrap { max-width: 1040px; margin: 0 auto; padding: 1.5rem 1.25rem 3rem; }
  .topbar {
    display: flex; align-items: center; justify-content: space-between; gap: 1rem;
    padding-bottom: 1.25rem; border-bottom: 1px solid var(--border);
  }
  .brand { display: flex; align-items: center; gap: 0.75rem; color: var(--text); font-weight: 700; font-size: 1.15rem; }
  .brand:hover { text-decoration: none; }
  .brand img { width: 38px; height: 38px; object-fit: contain; }
  .brand-sub { color: var(--muted); font-size: 0.85rem; font-weight: 500; }
  .hero { padding: 2rem 0 1.5rem; }
  .hero h1 {
    margin: 0 0 0.5rem;
    font-size: clamp(1.7rem, 3vw, 2.35rem);
    background: linear-gradient(95deg, #FDE047 0%, #FB923C 55%, #EF4444 100%);
    -webkit-background-clip: text;
    -webkit-text-fill-color: transparent;
  }
  .hero p { margin: 0 0 1.25rem; color: var(--muted); max-width: 640px; }
  .search-form { display: flex; gap: 0.65rem; max-width: 620px; }
  .search-input {
    flex: 1; padding: 0.78rem 1rem; border-radius: 10px;
    border: 1px solid var(--border); background: var(--bg-elev); color: var(--text);
    font-size: 0.98rem; outline: none;
  }
  .search-input:focus { border-color: var(--orange); box-shadow: 0 0 0 3px rgba(249, 115, 22, 0.2); }
  .btn {
    padding: 0.75rem 1.15rem; border-radius: 10px; border: 1px solid rgba(249, 115, 22, 0.45);
    background: linear-gradient(135deg, #F59E0B 0%, #EA580C 50%, #DC2626 100%);
    color: #FFFFFF; font-weight: 600; cursor: pointer;
  }
  .btn:hover { filter: brightness(1.08); }
  .stats { display: flex; gap: 1.25rem; flex-wrap: wrap; margin-top: 1rem; color: var(--muted); font-size: 0.88rem; }
  .stats strong { color: var(--orange); }
  .section-head { display: flex; align-items: baseline; justify-content: space-between; margin: 1.75rem 0 0.9rem; }
  .section-head h2 { margin: 0; font-size: 1.05rem; letter-spacing: 0.02em; color: var(--text); }
  .pkg-grid { display: grid; grid-template-columns: repeat(auto-fill, minmax(290px, 1fr)); gap: 0.95rem; }
  .pkg-card {
    display: flex; flex-direction: column; justify-content: space-between; gap: 0.65rem;
    padding: 1rem 1.1rem; border-radius: 12px; background: var(--bg-card);
    border: 1px solid var(--border); color: var(--text); transition: border-color 0.15s, transform 0.15s;
  }
  .pkg-card:hover { text-decoration: none; border-color: var(--border-hover); transform: translateY(-1px); }
  .pkg-card-head { display: flex; align-items: center; justify-content: space-between; gap: 0.5rem; }
  .pkg-name { font-weight: 700; font-size: 1.05rem; color: var(--orange); }
  .pkg-desc { margin: 0; color: var(--muted); font-size: 0.9rem; overflow-wrap: anywhere; }
  .pkg-meta { display: flex; align-items: center; justify-content: space-between; gap: 0.5rem; font-size: 0.78rem; color: var(--muted); }
  .pkg-meta code { background: rgba(23, 23, 23, 0.85); padding: 0.2rem 0.45rem; border-radius: 6px; color: #E5E5E5; }
  .badge {
    display: inline-block; padding: 0.14rem 0.5rem; border-radius: 999px;
    font-size: 0.75rem; font-weight: 600; border: 1px solid var(--border);
    background: rgba(249, 115, 22, 0.15); color: #FED7AA;
  }
  .badge-yanked { border-color: rgba(244, 63, 94, 0.45); background: var(--danger-bg); color: #FDA4AF; }
  .badge-latest { border-color: rgba(255, 184, 0, 0.45); background: rgba(255, 184, 0, 0.14); color: #FDE68A; }
  .detail-panel {
    margin-top: 1.5rem; padding: 1.35rem; border-radius: 14px;
    background: var(--bg-card); border: 1px solid var(--border);
  }
  .snippet {
    display: inline-flex; align-items: center; gap: 0.65rem;
    padding: 0.55rem 0.8rem; border-radius: 9px; background: var(--bg);
    border: 1px solid var(--border); margin: 0.75rem 0;
  }
  .copy-btn {
    padding: 0.25rem 0.6rem; border-radius: 6px; border: 1px solid var(--border);
    background: var(--bg-elev); color: var(--orange); font-size: 0.78rem; cursor: pointer;
  }
  table { width: 100%; border-collapse: collapse; margin-top: 0.85rem; font-size: 0.88rem; }
  th, td { text-align: left; padding: 0.65rem 0.55rem; border-bottom: 1px solid rgba(148, 163, 184, 0.16); vertical-align: top; }
  th { color: var(--muted); font-weight: 600; }
  .hash { font-size: 0.78rem; color: var(--muted); word-break: break-all; }
  .empty-state { padding: 2rem; text-align: center; border-radius: 12px; border: 1px dashed var(--border); color: var(--muted); grid-column: 1 / -1; }
</style>
</head>
<body>
<div class="wrap">
  <header class="topbar">
    <a class="brand" href="/">
      <img src="/logo.png" alt="Agni logo">
      <span>Agni Registry</span>
    </a>
    <span class="brand-sub">pkg.agnilang.org</span>
  </header>
  ${bodyHtml}
</div>
<script src="/app.js" defer></script>
</body>
</html>`;
}

function renderPackageCards(packages: PackageSummary[]): string {
  if (packages.length === 0) {
    return `<div class="empty-state">No packages published matching your query yet.</div>`;
  }
  return packages
    .map((p) => {
      const desc = escapeHtml(p.description || "No description provided.");
      const name = escapeHtml(p.name);
      const hrefName = encodeURIComponent(p.name);
      const licenseHtml = p.license ? `<span class="badge">${escapeHtml(p.license)}</span>` : "";
      const date = escapeHtml((p.updated_at || "").slice(0, 10));
      return `<a class="pkg-card" href="/packages/${hrefName}">
  <div class="pkg-card-head">
    <span class="pkg-name">${name}</span>
    ${licenseHtml}
  </div>
  <p class="pkg-desc">${desc}</p>
  <div class="pkg-meta">
    <code>agni add ${name}</code>
    <span>${date}</span>
  </div>
</a>`;
    })
    .join("\n");
}

function renderDetailHtml(detail: PackageDetail): string {
  const pkg = detail.package;
  const name = escapeHtml(pkg.name);
  const latestActive = detail.selected_version
    ? detail.versions.find((v) => v.version === detail.selected_version && !v.yanked)
    : undefined;
  const repoUrl = safeHttpUrl(pkg.repository);
  const homeUrl = safeHttpUrl(pkg.homepage);

  const metaBits: string[] = [];
  if (pkg.license) metaBits.push(`License: <span class="badge">${escapeHtml(pkg.license)}</span>`);
  if (detail.owners.length > 0) {
    metaBits.push(`Owners: ${detail.owners.map((o) => escapeHtml(o)).join(", ")}`);
  }
  if (repoUrl) metaBits.push(`<a href="${escapeHtml(repoUrl)}" rel="noopener noreferrer">Repository</a>`);
  if (homeUrl) metaBits.push(`<a href="${escapeHtml(homeUrl)}" rel="noopener noreferrer">Homepage</a>`);

  const rows = detail.versions
    .map((v) => {
      const ver = escapeHtml(v.version);
      const statusBadge = v.yanked
        ? `<span class="badge badge-yanked">YANKED</span>${v.yanked_reason ? ` <span class="hash">${escapeHtml(v.yanked_reason)}</span>` : ""}`
        : latestActive && latestActive.version === v.version
          ? `<span class="badge badge-latest">LATEST</span>`
          : `<span class="badge">ACTIVE</span>`;
      return `<tr>
  <td><code>${ver}</code></td>
  <td>${statusBadge}</td>
  <td>${escapeHtml(formatBytes(v.size_bytes))}</td>
  <td class="hash"><code>${escapeHtml(v.archive_sha256)}</code></td>
  <td>${escapeHtml(v.published_at.slice(0, 10))}</td>
</tr>`;
    })
    .join("\n");

  const body = `<div class="detail-panel">
  <div style="display:flex;align-items:center;justify-content:space-between;flex-wrap:wrap;gap:0.75rem;">
    <h1 style="margin:0;color:var(--orange);font-size:1.8rem;">${name}</h1>
    ${latestActive ? `<span class="badge badge-latest">v${escapeHtml(latestActive.version)}</span>` : `<span class="badge badge-yanked">All yanked</span>`}
  </div>
  <p style="color:var(--muted);margin:0.65rem 0 0.85rem;overflow-wrap:anywhere;">${escapeHtml(pkg.description || "No description provided.")}</p>
  <div class="snippet">
    <code>agni add ${name}</code>
    <button type="button" class="copy-btn" data-copy="agni add ${name}">Copy</button>
  </div>
  <div class="stats">${metaBits.map((b) => `<span>${b}</span>`).join("")}</div>
</div>
<div class="detail-panel">
  <h2 style="margin:0 0 0.5rem;font-size:1.05rem;">Versions (${detail.versions.length})</h2>
  <table>
    <thead>
      <tr>
        <th>Version</th>
        <th>Status</th>
        <th>Size</th>
        <th>Archive SHA-256</th>
        <th>Published</th>
      </tr>
    </thead>
    <tbody>
      ${rows || '<tr><td colspan="5" style="color:var(--muted);">No versions published.</td></tr>'}
    </tbody>
  </table>
</div>`;

  return renderLayout(`${pkg.name} — Agni Registry`, body);
}

export async function handleWebHome(c: Context<AppEnv>): Promise<Response> {
  const q = (c.req.query("q") ?? "").trim().slice(0, 64);
  const db = createDb(c.env.DB);

  const [packageRows, pkgCountRow, verCountRow] = await Promise.all([
    queryPackages(c.env, q, 24, 0, true),
    db.select({ cnt: count() }).from(packages).get(),
    db.select({ cnt: count() }).from(versions).get(),
  ]);

  const body = `<section class="hero">
  <h1>Agni Package Registry</h1>
  <p>Immutable content-addressed packages, Cargo-style sparse index, and BLAKE3 lockfile pinning for the Agni toolchain.</p>
  <form class="search-form" method="get" action="/">
    <input id="pkg-search" class="search-input" type="search" name="q" value="${escapeHtml(q)}" placeholder="Search packages by name or description..." aria-label="Search packages">
    <button class="btn" type="submit">Search</button>
  </form>
  <div class="stats">
    <span>Packages: <strong>${pkgCountRow?.cnt ?? 0}</strong></span>
    <span>Versions: <strong>${verCountRow?.cnt ?? 0}</strong></span>
    <span>Showing: <strong id="pkg-count">${packageRows.length}</strong></span>
  </div>
</section>
<div class="section-head">
  <h2>${q ? `Results for "${escapeHtml(q)}"` : "Recent Packages"}</h2>
</div>
<div id="pkg-grid" class="pkg-grid">
  ${renderPackageCards(packageRows)}
</div>`;

  return htmlResponse(renderLayout("Agni Registry — pkg.agnilang.org", body), 200, {
    "content-security-policy": WEB_CSP,
  });
}

export async function handleWebPackage(env: Env, rawName: string): Promise<Response> {
  let detail: PackageDetail | null = null;
  try {
    detail = await queryPackageDetail(env, rawName);
  } catch (err) {
    if (err instanceof HttpError && err.status === 400) {
      detail = null;
    } else {
      throw err;
    }
  }
  if (!detail) {
    const body = `<div class="detail-panel">
  <h1 style="margin:0 0 0.5rem;color:var(--danger);">Package not found</h1>
  <p style="color:var(--muted);">No package named <code>${escapeHtml(rawName)}</code> exists in this registry.</p>
  <p><a href="/">Back to registry index</a></p>
</div>`;
    return htmlResponse(renderLayout("Package not found — Agni Registry", body), 404, {
      "content-security-policy": WEB_CSP,
    });
  }
  return htmlResponse(renderDetailHtml(detail), 200, {
    "content-security-policy": WEB_CSP,
  });
}

export async function handleWebPackageVersion(
  env: Env,
  rawName: string,
  rawVersion: string,
): Promise<Response> {
  let detail: ExactReleaseDetail | null = null;
  try {
    detail = await queryExactReleaseDetail(env, rawName, rawVersion);
  } catch (err) {
    if (err instanceof HttpError && err.status === 400) {
      detail = null;
    } else {
      throw err;
    }
  }
  if (!detail) {
    const body = `<div class="detail-panel">
  <h1 style="margin:0 0 0.5rem;color:var(--danger);">Version not found</h1>
  <p style="color:var(--muted);">No version <code>${escapeHtml(rawName)}@${escapeHtml(rawVersion)}</code> exists in this registry.</p>
  <p><a href="/">Back to registry index</a></p>
</div>`;
    return htmlResponse(renderLayout("Version not found — Agni Registry", body), 404, {
      "content-security-policy": WEB_CSP,
    });
  }
  const name = escapeHtml(detail.name);
  const ver = escapeHtml(detail.version);
  const badge = detail.yanked
    ? `<span class="badge badge-yanked">YANKED</span>`
    : `<span class="badge badge-latest">v${ver}</span>`;
  const body = `<div class="detail-panel">
  <div style="display:flex;align-items:center;justify-content:space-between;flex-wrap:wrap;gap:0.75rem;">
    <h1 style="margin:0;color:var(--orange);font-size:1.8rem;">${name} <span style="color:var(--muted);font-size:1.1rem;">${ver}</span></h1>
    ${badge}
  </div>
  <p style="color:var(--muted);margin:0.65rem 0 0.85rem;overflow-wrap:anywhere;">${escapeHtml(detail.description || "No description provided.")}</p>
  <div class="snippet">
    <code>agni add ${name}@${ver}</code>
    <button type="button" class="copy-btn" data-copy="agni add ${name}@${ver}">Copy</button>
  </div>
  <div class="hash">SHA-256: <code>${escapeHtml(detail.archive_sha256)}</code></div>
</div>`;
  return htmlResponse(renderLayout(`${detail.name} ${detail.version} — Agni Registry`, body), 200, {
    "content-security-policy": WEB_CSP,
  });
}
