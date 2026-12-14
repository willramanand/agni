import { count } from "drizzle-orm";
import type { Context } from "hono";
import type { PackageDetail, PackageSummary } from "./publish.js";
import { queryPackageDetail, queryPackages } from "./publish.js";
import { createDb, packages, versions } from "./schema.js";
import type { AppEnv, Env } from "./types.js";
import { escapeHtml, htmlResponse, HttpError } from "./types.js";

const WEB_CSP =
  "default-src 'self'; img-src 'self' data:; style-src 'unsafe-inline'; base-uri 'none'; form-action 'self'";

const FALLBACK_LOGO_SVG = `<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64" width="64" height="64" fill="none">
  <polygon points="32,4 56,18 56,46 32,60 8,46 8,18" fill="#06111c" stroke="#00d9ff" stroke-width="3.5" stroke-linejoin="round"/>
  <g stroke="#38bdf8" stroke-width="3.5" stroke-linecap="round" stroke-linejoin="round">
    <rect x="20" y="26" width="14" height="10" rx="5" transform="rotate(-35 27 31)"/>
    <rect x="30" y="28" width="14" height="10" rx="5" transform="rotate(-35 37 33)" stroke="#00d9ff"/>
  </g>
</svg>`;

/** Serves the R2-hosted Clynx logo PNG when uploaded, falling back to a compact inline SVG badge. */
export async function handleLogoPng(env: Env): Promise<Response> {
  const obj = await env.STATIC_BUCKET.get("assets/clynx-logo.png");
  if (obj !== null) {
    return new Response(obj.body, {
      status: 200,
      headers: {
        "content-type": "image/png",
        "cache-control": "public, max-age=86400",
        "x-content-type-options": "nosniff",
      },
    });
  }
  return new Response(FALLBACK_LOGO_SVG, {
    status: 200,
    headers: {
      "content-type": "image/svg+xml; charset=utf-8",
      "content-security-policy": "sandbox",
      "cache-control": "public, max-age=86400",
      "x-content-type-options": "nosniff",
    },
  });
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
      cmd.textContent = "clynx add " + pkg.name;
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
<link rel="icon" type="image/png" href="/logo.png">
<style>
  :root {
    --bg: #080912;
    --bg-elev: #111324;
    --bg-card: #15182e;
    --border: rgba(139, 92, 246, 0.24);
    --border-hover: rgba(34, 211, 238, 0.55);
    --text: #f1f5f9;
    --muted: #94a3b8;
    --purple: #a855f7;
    --cyan: #22d3ee;
    --danger: #f43f5e;
    --danger-bg: rgba(244, 63, 94, 0.14);
  }
  * { box-sizing: border-box; }
  body {
    margin: 0;
    min-height: 100vh;
    font-family: ui-sans-serif, system-ui, -apple-system, Segoe UI, Roboto, sans-serif;
    background:
      radial-gradient(circle at 15% 0%, rgba(168, 85, 247, 0.16), transparent 42%),
      radial-gradient(circle at 85% 10%, rgba(34, 211, 238, 0.14), transparent 40%),
      var(--bg);
    color: var(--text);
    line-height: 1.5;
  }
  a { color: var(--cyan); text-decoration: none; }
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
  .brand img { width: 38px; height: 38px; border-radius: 9px; object-fit: cover; border: 1px solid var(--border); }
  .brand-sub { color: var(--muted); font-size: 0.85rem; font-weight: 500; }
  .hero { padding: 2rem 0 1.5rem; }
  .hero h1 {
    margin: 0 0 0.5rem;
    font-size: clamp(1.7rem, 3vw, 2.35rem);
    background: linear-gradient(95deg, #f8fafc 15%, var(--cyan) 65%, var(--purple) 100%);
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
  .search-input:focus { border-color: var(--cyan); box-shadow: 0 0 0 3px rgba(34, 211, 238, 0.14); }
  .btn {
    padding: 0.75rem 1.15rem; border-radius: 10px; border: 1px solid var(--border);
    background: linear-gradient(135deg, rgba(168, 85, 247, 0.28), rgba(34, 211, 238, 0.24));
    color: var(--text); font-weight: 600; cursor: pointer;
  }
  .btn:hover { border-color: var(--border-hover); }
  .stats { display: flex; gap: 1.25rem; flex-wrap: wrap; margin-top: 1rem; color: var(--muted); font-size: 0.88rem; }
  .stats strong { color: var(--cyan); }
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
  .pkg-name { font-weight: 700; font-size: 1.05rem; color: var(--cyan); }
  .pkg-desc { margin: 0; color: var(--muted); font-size: 0.9rem; overflow-wrap: anywhere; }
  .pkg-meta { display: flex; align-items: center; justify-content: space-between; gap: 0.5rem; font-size: 0.78rem; color: var(--muted); }
  .pkg-meta code { background: rgba(8, 9, 18, 0.75); padding: 0.2rem 0.45rem; border-radius: 6px; color: #e2e8f0; }
  .badge {
    display: inline-block; padding: 0.14rem 0.5rem; border-radius: 999px;
    font-size: 0.75rem; font-weight: 600; border: 1px solid var(--border);
    background: rgba(168, 85, 247, 0.15); color: #e9d5ff;
  }
  .badge-yanked { border-color: rgba(244, 63, 94, 0.45); background: var(--danger-bg); color: #fda4af; }
  .badge-latest { border-color: rgba(34, 211, 238, 0.45); background: rgba(34, 211, 238, 0.14); color: #a5f3fc; }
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
    background: var(--bg-elev); color: var(--cyan); font-size: 0.78rem; cursor: pointer;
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
      <img src="/logo.png" alt="Clynx logo">
      <span>Clynx Registry</span>
    </a>
    <span class="brand-sub">pkg.willram.dev</span>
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
    <code>clynx add ${name}</code>
    <span>${date}</span>
  </div>
</a>`;
    })
    .join("\n");
}

function renderDetailHtml(detail: PackageDetail): string {
  const pkg = detail.package;
  const name = escapeHtml(pkg.name);
  const latestActive = detail.versions.find((v) => !v.yanked);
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
    <h1 style="margin:0;color:var(--cyan);font-size:1.8rem;">${name}</h1>
    ${latestActive ? `<span class="badge badge-latest">v${escapeHtml(latestActive.version)}</span>` : `<span class="badge badge-yanked">All yanked</span>`}
  </div>
  <p style="color:var(--muted);margin:0.65rem 0 0.85rem;overflow-wrap:anywhere;">${escapeHtml(pkg.description || "No description provided.")}</p>
  <div class="snippet">
    <code>clynx add ${name}</code>
    <button type="button" class="copy-btn" data-copy="clynx add ${name}">Copy</button>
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

  return renderLayout(`${pkg.name} — Clynx Registry`, body);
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
  <h1>Clynx Package Registry</h1>
  <p>Immutable content-addressed packages, Cargo-style sparse index, and BLAKE3 lockfile pinning for the Clynx toolchain.</p>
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

  return htmlResponse(renderLayout("Clynx Registry — pkg.willram.dev", body), 200, {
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
    return htmlResponse(renderLayout("Package not found — Clynx Registry", body), 404, {
      "content-security-policy": WEB_CSP,
    });
  }
  return htmlResponse(renderDetailHtml(detail), 200, {
    "content-security-policy": WEB_CSP,
  });
}
