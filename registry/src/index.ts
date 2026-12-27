import { and, asc, desc, eq, gt, sql } from "drizzle-orm";
import { Hono } from "hono";
import {
  createApiAuthRoutes,
  createOAuthRoutes,
  createTokenRoutes,
  handleMe,
  handleWhoami,
} from "./auth.js";
import { sha256TextHex } from "./blake3.js";
import { handleConfigJson, HTML_SEO_CACHE_QUERY } from "./index_gen.js";
import {
  handleCreateTrustedPublisher,
  handleDeleteTrustedPublisher,
  handleListTrustedPublishers,
  handleOidcExchange,
} from "./oidc.js";
import {
  handleAcceptInvitation,
  handleAddOrgMember,
  handleCreateInvitation,
  handleCreateOrg,
  handleListInvitations,
  handleListOrgMembers,
  handleListOrgs,
  handlePackageAudit,
  handleRemoveOrgMember,
  handleTransferOwnership,
} from "./orgs.js";
import {
  createPackageRoutes,
  handleCatalogJson,
  handleListAdvisories,
  handleMyPackages,
} from "./publish.js";
import { enforceRateLimit, pruneExpiredState } from "./rate_limit.js";
import { extractReleaseMetadata, selectReleasePolicy } from "./release_policy.js";
import { createDb, owners, packages, users, versions } from "./schema.js";
import { handleSourceFile, handleSourceList } from "./source_browser.js";
import { isIndexablePackageTab, isPackageTab } from "./tabs.js";
import type { AppEnv, Env } from "./types.js";
import { clientIp, computeWeakEtag, HttpError, jsonResponse, matchesIfNoneMatch } from "./types.js";
import { validatePackageName, validateVersionString } from "./validate.js";
import {
  handleAppJs,
  handleLogoPng,
  handleWebHome,
  handleWebPackage,
  handleWebPackageVersion,
} from "./web.js";

function getDefaultCache(): Cache | null {
  try {
    const g = globalThis as unknown as { caches?: { default?: Cache } };
    return g.caches?.default ?? null;
  } catch {
    return null;
  }
}

const SPA_CSP =
  "default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline' https://fonts.googleapis.com; font-src 'self' https://fonts.gstatic.com; img-src 'self' data: https:; connect-src 'self'; base-uri 'none'; form-action 'self'; frame-ancestors 'none'";

const ROBOTS_TXT = "User-agent: *\nAllow: /\nSitemap: https://pkg.agnilang.org/sitemap.xml\n";
export const SITEMAP_PAGE_SIZE = 1000;

const PUBLIC_STATIC_FILES = new Set([
  "/agni-flame.svg",
  "/agni-registry-dark.svg",
  "/agni-registry-light.svg",
  "/og-card.png",
  "/theme-init.js",
]);

interface PageSeo {
  title: string;
  description: string;
  canonical?: string | undefined;
  robots?: string | undefined;
  ogType?: "website" | "article" | undefined;
  jsonLd?: Record<string, unknown> | undefined;
  initialBodyHtml?: string | undefined;
}

function escapeSeo(s: string): string {
  return s
    .replace(/&/g, "&amp;")
    .replace(/"/g, "&quot;")
    .replace(/'/g, "&#39;")
    .replace(/</g, "&lt;")
    .replace(/>/g, "&gt;");
}

function escapeXml(s: string): string {
  return escapeSeo(s);
}

function safeExternalUrl(raw: string | null | undefined): string | null {
  if (!raw) return null;
  const trimmed = raw.trim();
  if (!trimmed) return null;
  try {
    const parsed = new URL(trimmed);
    return parsed.protocol === "https:" ? parsed.toString() : null;
  } catch {
    return null;
  }
}

export function formatValidLastmod(updatedAt: string | null | undefined, today: string): string | null {
  if (!updatedAt) return null;
  const match = /^(\d{4}-\d{2}-\d{2})/.exec(updatedAt.trim());
  if (!match) return null;
  const dateStr = match[1]!;
  const parsed = Date.parse(`${dateStr}T00:00:00.000Z`);
  if (Number.isNaN(parsed)) return null;
  if (new Date(parsed).toISOString().slice(0, 10) !== dateStr) return null;
  if (dateStr > today) return null;
  return dateStr;
}

export interface SitemapPackageRow {
  name: string;
  updatedAt: string;
}

export async function collectAllSitemapPackages(
  db: ReturnType<typeof createDb>,
  pageSize: number = SITEMAP_PAGE_SIZE,
): Promise<SitemapPackageRow[]> {
  const effectivePageSize = Math.max(1, Math.floor(pageSize));
  const out: SitemapPackageRow[] = [];
  let lastName: string | null = null;
  while (true) {
    const page: SitemapPackageRow[] = lastName === null
      ? await db
          .select({ name: packages.name, updatedAt: packages.updatedAt })
          .from(packages)
          .orderBy(asc(packages.name))
          .limit(effectivePageSize)
          .all()
      : await db
          .select({ name: packages.name, updatedAt: packages.updatedAt })
          .from(packages)
          .where(gt(packages.name, lastName))
          .orderBy(asc(packages.name))
          .limit(effectivePageSize)
          .all();
    if (page.length === 0) break;
    out.push(...page);
    if (page.length < effectivePageSize) break;
    lastName = page[page.length - 1]!.name;
  }
  return out;
}

async function isOfficialPackage(db: ReturnType<typeof createDb>, name: string): Promise<boolean> {
  const row = await db
    .select({ githubId: users.githubId })
    .from(owners)
    .innerJoin(users, eq(users.id, owners.userId))
    .where(and(eq(owners.packageName, name), eq(users.githubId, 0)))
    .get();
  return Boolean(row);
}

function externalLinkRel(official: boolean): string {
  return official ? "noopener noreferrer" : "ugc noopener noreferrer";
}

function buildInitialHomeHtml(): string {
  return `<main class="mx-auto max-w-4xl px-4 py-12 space-y-4"><h1>Agni Package Registry</h1><p>Find, inspect, and publish libraries and frameworks for the Agni programming language using <code>agni add</code> and <code>agni publish</code>.</p><nav aria-label="Registry links"><ul><li><a href="/packages">Browse packages</a></li><li><a href="/docs/publishing">Publishing documentation</a></li><li><a href="https://agnilang.org/">Agni programming language</a></li></ul></nav></main>`;
}

function buildInitialCatalogHtml(rows: readonly { name: string; description: string }[]): string {
  const items = rows
    .map((r) => {
      const href = `/packages/${encodeURIComponent(r.name)}`;
      const desc = r.description.trim();
      return desc
        ? `<li><a href="${escapeSeo(href)}">${escapeSeo(r.name)}</a> — ${escapeSeo(desc.slice(0, 140))}</li>`
        : `<li><a href="${escapeSeo(href)}">${escapeSeo(r.name)}</a></li>`;
    })
    .join("");
  const listHtml = items
    ? `<ul>${items}</ul>`
    : `<p>No packages are published yet.</p>`;
  return `<main class="mx-auto max-w-4xl px-4 py-12 space-y-4"><h1>Packages</h1><p>Browse libraries, frameworks, and tools for the Agni programming language.</p>${listHtml}<p><a href="/docs/publishing">Publish a package</a> · <a href="/">Registry home</a></p></main>`;
}

function buildInitialPublishingDocsHtml(): string {
  return `<main class="mx-auto max-w-4xl px-4 py-12 space-y-4"><h1>Publishing &amp; Registry API Docs</h1><p>Publish Agni packages to pkg.agnilang.org with the Agni CLI and optional CI trusted publishing.</p><h2>Quickstart</h2><ul><li>Authenticate locally with <code>agni login</code> (or <code>agni login --device</code>).</li><li>Configure package metadata in <code>agni.toml</code> (name, version, license, repository, description).</li><li>Validate with <code>agni publish --dry-run</code> and publish with <code>agni publish</code>.</li><li>Use trusted publishing (GitHub Actions OIDC) for automated releases without long-lived tokens.</li></ul><nav aria-label="Related links"><ul><li><a href="/packages">Browse packages</a></li><li><a href="https://agnilang.org/docs/02-toolchain">Agni CLI guide</a></li></ul></nav></main>`;
}

function buildInitialPackageHtml(opts: {
  name: string;
  description: string;
  selectedVersion?: string | null | undefined;
  license?: string | null | undefined;
  repository?: string | null | undefined;
  homepage?: string | null | undefined;
  official: boolean;
  allYanked?: boolean | undefined;
  yanked?: boolean | undefined;
  yankedReason?: string | null | undefined;
  isPinnedVersion?: boolean | undefined;
}): string {
  const rel = externalLinkRel(opts.official);
  const safeRepo = safeExternalUrl(opts.repository);
  const safeHome = safeExternalUrl(opts.homepage);
  const parts: string[] = [
    `<h1>${escapeSeo(opts.name)}${opts.isPinnedVersion && opts.selectedVersion ? ` ${escapeSeo(opts.selectedVersion)}` : ""}</h1>`,
    `<p>${escapeSeo(opts.description)}</p>`,
  ];
  if (opts.allYanked) {
    parts.push(`<p role="alert">All versions of this package are yanked.</p>`);
  } else if (opts.yanked && opts.selectedVersion) {
    const reason = opts.yankedReason?.trim();
    parts.push(
      `<p role="alert">Version v${escapeSeo(opts.selectedVersion)} has been yanked.${reason ? ` Reason: ${escapeSeo(reason)}` : ""}</p>`,
    );
  }
  if (!opts.allYanked && !opts.yanked) {
    const installCmd = opts.selectedVersion
      ? `agni add ${opts.name}@${opts.selectedVersion}`
      : `agni add ${opts.name}`;
    parts.push(`<pre><code>${escapeSeo(installCmd)}</code></pre>`);
  }
  const metaItems: string[] = [];
  if (opts.selectedVersion) {
    metaItems.push(`<li>Version: ${escapeSeo(opts.selectedVersion)}</li>`);
  }
  if (opts.license && opts.license.trim()) {
    metaItems.push(`<li>License: ${escapeSeo(opts.license.trim())}</li>`);
  }
  if (safeRepo) {
    metaItems.push(`<li><a href="${escapeSeo(safeRepo)}" rel="${rel}">Source repository</a></li>`);
  }
  if (safeHome) {
    metaItems.push(`<li><a href="${escapeSeo(safeHome)}" rel="${rel}">Homepage</a></li>`);
  }
  if (metaItems.length > 0) {
    parts.push(`<ul>${metaItems.join("")}</ul>`);
  }
  const navLinks: string[] = [`<li><a href="/packages">Browse packages</a></li>`];
  if (opts.selectedVersion) {
    const encodedName = encodeURIComponent(opts.name);
    const encodedVer = encodeURIComponent(opts.selectedVersion);
    if (opts.isPinnedVersion) {
      navLinks.push(`<li><a href="/packages/${encodedName}">Package overview</a></li>`);
    } else {
      navLinks.push(`<li><a href="/packages/${encodedName}/${encodedVer}">Version ${escapeSeo(opts.selectedVersion)}</a></li>`);
    }
    navLinks.push(`<li><a href="/packages/${encodedName}/${encodedVer}/source">Browse source</a></li>`);
  }
  parts.push(`<nav aria-label="Package links"><ul>${navLinks.join("")}</ul></nav>`);
  return `<main class="mx-auto max-w-4xl px-4 py-12 space-y-4">${parts.join("")}</main>`;
}

function buildInitialNotFoundHtml(heading: string, message: string, extraLink?: { href: string; label: string }): string {
  const links = [
    ...(extraLink ? [`<li><a href="${escapeSeo(extraLink.href)}">${escapeSeo(extraLink.label)}</a></li>`] : []),
    `<li><a href="/packages">Browse packages</a></li>`,
    `<li><a href="/">Registry home</a></li>`,
  ];
  return `<main class="mx-auto max-w-3xl px-4 py-16 space-y-4"><h1>${escapeSeo(heading)}</h1><p>${escapeSeo(message)}</p><nav aria-label="Recovery links"><ul>${links.join("")}</ul></nav></main>`;
}

async function serveSpaAsset(
  request: Request,
  assets: Fetcher,
  seo?: PageSeo,
  statusOverride?: number,
  cacheControlOverride?: string,
): Promise<Response> {
  const targetReq = seo
    ? new Request(new URL("/index.html", request.url).toString(), { method: "GET" })
    : request;
  const assetResp = await assets.fetch(targetReq);
  if (seo && !assetResp.ok) {
    return new Response(request.method === "HEAD" ? null : "Service Unavailable", {
      status: 503,
      statusText: "Service Unavailable",
      headers: {
        "content-type": "text/plain; charset=utf-8",
        "cache-control": "no-store",
        "x-content-type-options": "nosniff",
      },
    });
  }
  const contentType = assetResp.headers.get("content-type") ?? "";
  const headers = new Headers(assetResp.headers);
  headers.set("x-content-type-options", "nosniff");
  const status = statusOverride ?? assetResp.status;
  if (cacheControlOverride) {
    headers.set("cache-control", cacheControlOverride);
  }
  if (contentType.includes("text/html")) {
    headers.set("content-security-policy", SPA_CSP);
    headers.set("x-frame-options", "DENY");
    headers.set("referrer-policy", "strict-origin-when-cross-origin");
    if (seo) {
      let html = await assetResp.text();
      html = html.replace(/<title>[^<]*<\/title>/, () => `<title>${escapeSeo(seo.title)}</title>`);
      html = html.replace(
        /<meta\s+name="description"[\s\S]*?\/>/,
        () => `<meta name="description" content="${escapeSeo(seo.description)}" />`,
      );
      if (seo.ogType) {
        html = html.replace(
          /<meta\s+property="og:type"[\s\S]*?\/>/,
          () => `<meta property="og:type" content="${escapeSeo(seo.ogType!)}" />`,
        );
      }
      const isNoindex =
        status >= 400 || Boolean(seo.robots && seo.robots.toLowerCase().includes("noindex"));
      const tags: string[] = [];
      if (seo.robots) {
        tags.push(`<meta name="robots" content="${escapeSeo(seo.robots)}" />`);
      } else if (status >= 400) {
        tags.push(`<meta name="robots" content="noindex" />`);
      }
      if (!isNoindex && seo.canonical) {
        tags.push(`<link rel="canonical" href="${escapeSeo(seo.canonical)}" />`);
        tags.push(`<meta property="og:url" content="${escapeSeo(seo.canonical)}" />`);
      }
      tags.push(`<meta property="og:title" content="${escapeSeo(seo.title)}" />`);
      tags.push(`<meta property="og:description" content="${escapeSeo(seo.description)}" />`);
      tags.push(`<meta name="twitter:title" content="${escapeSeo(seo.title)}" />`);
      tags.push(`<meta name="twitter:description" content="${escapeSeo(seo.description)}" />`);
      if (!isNoindex && seo.jsonLd) {
        tags.push(`<script type="application/ld+json">${JSON.stringify(seo.jsonLd).replace(/</g, "\\u003c")}</script>`);
      }
      html = html.replace("</head>", () => `    ${tags.join("\n    ")}\n  </head>`);
      if (seo.initialBodyHtml) {
        html = html.replace(
          /<div id="root">\s*<\/div>/,
          () => `<div id="root">${seo.initialBodyHtml}</div>`,
        );
      }
      headers.delete("content-length");
      headers.delete("etag");
      return new Response(request.method === "HEAD" ? null : html, {
        status,
        statusText: status === 404 ? "Not Found" : assetResp.statusText,
        headers,
      });
    }
  }
  return new Response(request.method === "HEAD" ? null : assetResp.body, {
    status,
    statusText: status === 404 ? "Not Found" : assetResp.statusText,
    headers,
  });
}

function servePrivateSpaRoute(request: Request, assets: Fetcher, title: string, description: string): Promise<Response> {
  return serveSpaAsset(
    request,
    assets,
    {
      title,
      description,
      robots: "noindex",
    },
    200,
    "private, no-store",
  );
}

function isAuthCachePrivatePath(path: string): boolean {
  return (
    path === "/dashboard" ||
    path.startsWith("/dashboard/") ||
    path === "/login" ||
    path === "/tokens" ||
    path === "/account" ||
    path.startsWith("/invitations/") ||
    path.startsWith("/auth/") ||
    path.startsWith("/api/v1/auth/") ||
    path === "/api/v1/tokens" ||
    path.startsWith("/api/v1/tokens/") ||
    path === "/api/v1/me" ||
    path.startsWith("/api/v1/me/") ||
    path === "/api/v1/whoami" ||
    path === "/api/v1/orgs" ||
    path.startsWith("/api/v1/orgs/") ||
    path.startsWith("/api/v1/invitations/") ||
    path.startsWith("/api/v1/oidc/") ||
    /^\/api\/v1\/packages\/[^/]+\/(invitations|transfer|audit|trusted-publishers)(\/|$)/.test(path)
  );
}

export const app = new Hono<AppEnv>();

app.use("*", async (c, next) => {
  await next();
  if (isAuthCachePrivatePath(c.req.path)) {
    try {
      c.res.headers.set("cache-control", "private, no-store");
    } catch {
      const cloned = new Headers(c.res.headers);
      cloned.set("cache-control", "private, no-store");
      c.res = new Response(c.res.body, {
        status: c.res.status,
        statusText: c.res.statusText,
        headers: cloned,
      });
    }
  }
});

app.get("/logo.png", (c) => handleLogoPng(c.env, c.req.raw));
app.get("/favicon.ico", (c) => handleLogoPng(c.env, c.req.raw));
app.get("/config.json", (c) => handleConfigJson(c.env, c.req.raw));

app.on(["GET", "HEAD"], "/robots.txt", (c) => {
  return new Response(c.req.method === "HEAD" ? null : ROBOTS_TXT, {
    status: 200,
    headers: {
      "content-type": "text/plain; charset=utf-8",
      "cache-control": "public, max-age=3600",
    },
  });
});

app.on(["GET", "HEAD"], "/sitemap.xml", async (c) => {
  const apiBase = c.env.API_BASE_URL.replace(/\/+$/, "");
  const cache = getDefaultCache();
  const cacheKey = new Request(`${apiBase}/sitemap.xml${HTML_SEO_CACHE_QUERY}`, { method: "GET" });
  const cacheControl = "public, max-age=3600";
  const isHead = c.req.method === "HEAD";

  if (cache) {
    const cached = await cache.match(cacheKey).catch(() => undefined);
    if (cached) {
      const cachedEtag = cached.headers.get("etag");
      if (cachedEtag && matchesIfNoneMatch(c.req.raw, cachedEtag)) {
        return new Response(null, {
          status: 304,
          headers: { etag: cachedEtag, "cache-control": cacheControl },
        });
      }
      if (isHead) {
        return new Response(null, { status: cached.status, headers: cached.headers });
      }
      return cached;
    }
  }

  const db = createDb(c.env.DB);
  const rows = await collectAllSitemapPackages(db, SITEMAP_PAGE_SIZE);
  const today = new Date().toISOString().slice(0, 10);
  const entries = [
    `  <url><loc>https://pkg.agnilang.org/</loc></url>`,
    `  <url><loc>https://pkg.agnilang.org/packages</loc></url>`,
    `  <url><loc>https://pkg.agnilang.org/docs/publishing</loc></url>`,
    ...rows.map((r) => {
      const loc = escapeXml(`https://pkg.agnilang.org/packages/${encodeURIComponent(r.name)}`);
      const mod = formatValidLastmod(r.updatedAt, today);
      return mod
        ? `  <url><loc>${loc}</loc><lastmod>${mod}</lastmod></url>`
        : `  <url><loc>${loc}</loc></url>`;
    }),
  ];
  const xml = `<?xml version="1.0" encoding="UTF-8"?>\n<urlset xmlns="http://www.sitemaps.org/schemas/sitemap/0.9">\n${entries.join("\n")}\n</urlset>\n`;
  const etag = await computeWeakEtag(xml);
  const headers = {
    "content-type": "application/xml; charset=utf-8",
    "cache-control": cacheControl,
    etag,
  };
  const response = new Response(xml, { status: 200, headers });
  if (cache) {
    await cache.put(cacheKey, response.clone()).catch(() => undefined);
  }
  if (matchesIfNoneMatch(c.req.raw, etag)) {
    return new Response(null, {
      status: 304,
      headers: { etag, "cache-control": cacheControl },
    });
  }
  if (isHead) {
    return new Response(null, { status: 200, headers });
  }
  return response;
});

app.get("/healthz", async (c) => {
  if (c.req.query("deep") !== "1") {
    return jsonResponse({ ok: true, service: "agni-registry" });
  }
  const apiBase = c.env.API_BASE_URL.replace(/\/+$/, "");
  const cache = getDefaultCache();
  const cacheKey = new Request(`${apiBase}/healthz?deep=1`, { method: "GET" });
  if (cache) {
    const cached = await cache.match(cacheKey).catch(() => undefined);
    if (cached) {
      return cached;
    }
  }
  const db = createDb(c.env.DB);
  const ipHash = sha256TextHex(clientIp(c.req.raw)).slice(0, 16);
  await enforceRateLimit(db, `healthz:${ipHash}`, 60, 10, c.env.RL_PUBLIC);
  await db.run(sql`SELECT 1`);
  const resp = jsonResponse(
    { ok: true, service: "agni-registry", db: "ok" },
    200,
    { "cache-control": "public, max-age=15" },
  );
  if (cache) {
    await cache.put(cacheKey, resp.clone()).catch(() => undefined);
  }
  return resp;
});

app.route("/auth/github", createOAuthRoutes());
app.route("/api/v1/auth", createApiAuthRoutes());
app.get("/api/v1/catalog.json", handleCatalogJson);
app.get("/api/v1/advisories", handleListAdvisories);
app.get("/api/v1/whoami", handleWhoami);
app.get("/api/v1/me", handleMe);
app.get("/api/v1/me/packages", handleMyPackages);
app.route("/api/v1/tokens", createTokenRoutes());
app.get("/api/v1/orgs", handleListOrgs);
app.post("/api/v1/orgs", handleCreateOrg);
app.get("/api/v1/orgs/:slug/members", (c) => handleListOrgMembers(c, c.req.param("slug")));
app.post("/api/v1/orgs/:slug/members", (c) => handleAddOrgMember(c, c.req.param("slug")));
app.delete("/api/v1/orgs/:slug/members/:login", (c) =>
  handleRemoveOrgMember(c, c.req.param("slug"), c.req.param("login")),
);
app.post("/api/v1/invitations/:token/accept", (c) =>
  handleAcceptInvitation(c, c.req.param("token")),
);
app.post("/api/v1/oidc/exchange", handleOidcExchange);
app.get("/api/v1/packages/:name/invitations", (c) =>
  handleListInvitations(c, c.req.param("name")),
);
app.post("/api/v1/packages/:name/invitations", (c) =>
  handleCreateInvitation(c, c.req.param("name")),
);
app.post("/api/v1/packages/:name/transfer", (c) =>
  handleTransferOwnership(c, c.req.param("name")),
);
app.get("/api/v1/packages/:name/audit", (c) => handlePackageAudit(c, c.req.param("name")));
app.get("/api/v1/packages/:name/trusted-publishers", (c) =>
  handleListTrustedPublishers(c, c.req.param("name")),
);
app.post("/api/v1/packages/:name/trusted-publishers", (c) =>
  handleCreateTrustedPublisher(c, c.req.param("name")),
);
app.delete("/api/v1/packages/:name/trusted-publishers/:id", (c) =>
  handleDeleteTrustedPublisher(c, c.req.param("name"), c.req.param("id")),
);
app.get("/api/v1/packages/:name/versions/:version/source", (c) =>
  handleSourceList(c, c.req.param("name"), c.req.param("version")),
);
app.get("/api/v1/packages/:name/versions/:version/source/*", (c) =>
  handleSourceFile(c, c.req.param("name"), c.req.param("version")),
);
app.route("/api/v1/packages", createPackageRoutes());

app.on(["GET", "HEAD"], "/", (c) => {
  if (c.env.ASSETS) {
    return serveSpaAsset(
      c.req.raw,
      c.env.ASSETS,
      {
        title: "Agni Package Registry — pkg.agnilang.org",
        description:
          "Official sparse package registry for the Agni programming language. Discover and publish Agni libraries and frameworks.",
        canonical: "https://pkg.agnilang.org/",
        ogType: "website",
        jsonLd: {
          "@context": "https://schema.org",
          "@type": "WebSite",
          name: "Agni Package Registry",
          url: "https://pkg.agnilang.org/",
          potentialAction: {
            "@type": "SearchAction",
            target: "https://pkg.agnilang.org/packages?q={search_term_string}",
            "query-input": "required name=search_term_string",
          },
        },
        initialBodyHtml: buildInitialHomeHtml(),
      },
      200,
      "public, max-age=300",
    );
  }
  return handleWebHome(c);
});

app.on(["GET", "HEAD"], "/packages", async (c) => {
  if (!c.env.ASSETS) {
    return handleWebHome(c);
  }
  const url = new URL(c.req.url);
  let hasNonCanonicalParams = false;
  url.searchParams.forEach((_value, key) => {
    if (key !== "sort") hasNonCanonicalParams = true;
  });
  const db = createDb(c.env.DB);
  const topRows = await db
    .select({ name: packages.name, description: packages.description })
    .from(packages)
    .orderBy(desc(packages.updatedAt), asc(packages.name))
    .limit(50)
    .all();

  return serveSpaAsset(
    c.req.raw,
    c.env.ASSETS,
    {
      title: "Packages — Agni Package Registry",
      description:
        "Browse and search libraries, frameworks, and tools for the Agni programming language on pkg.agnilang.org.",
      ...(hasNonCanonicalParams
        ? { robots: "noindex" }
        : {
            canonical: "https://pkg.agnilang.org/packages",
            jsonLd: {
              "@context": "https://schema.org",
              "@type": "CollectionPage",
              name: "Agni Packages",
              url: "https://pkg.agnilang.org/packages",
              description:
                "Browse and search libraries, frameworks, and tools for the Agni programming language.",
            },
          }),
      ogType: "website",
      initialBodyHtml: buildInitialCatalogHtml(topRows),
    },
    200,
    hasNonCanonicalParams ? "private, no-store" : "public, max-age=300",
  );
});

app.on(["GET", "HEAD"], "/docs/publishing", (c) => {
  if (!c.env.ASSETS) {
    return jsonResponse({ error: "not_found", message: "Route not found" }, 404);
  }
  return serveSpaAsset(
    c.req.raw,
    c.env.ASSETS,
    {
      title: "Publishing Packages — Agni Package Registry",
      description:
        "Learn how to authenticate with agni login, configure agni.toml, publish releases, and set up trusted publishing on pkg.agnilang.org.",
      canonical: "https://pkg.agnilang.org/docs/publishing",
      ogType: "article",
      jsonLd: {
        "@context": "https://schema.org",
        "@type": "TechArticle",
        headline: "Publishing Packages — Agni Package Registry",
        url: "https://pkg.agnilang.org/docs/publishing",
        description:
          "Guide to authenticating with agni login, configuring agni.toml, publishing packages, and setting up trusted publishing.",
      },
      initialBodyHtml: buildInitialPublishingDocsHtml(),
    },
    200,
    "public, max-age=300",
  );
});

app.on(["GET", "HEAD"], "/dashboard", (c) => {
  if (!c.env.ASSETS) return jsonResponse({ error: "not_found" }, 404);
  return servePrivateSpaRoute(
    c.req.raw,
    c.env.ASSETS,
    "Dashboard — Agni Package Registry",
    "Manage your published Agni packages, organizations, and API tokens.",
  );
});
app.on(["GET", "HEAD"], "/dashboard/*", (c) => {
  if (!c.env.ASSETS) return jsonResponse({ error: "not_found" }, 404);
  return servePrivateSpaRoute(
    c.req.raw,
    c.env.ASSETS,
    "Dashboard — Agni Package Registry",
    "Manage your published Agni packages, organizations, and API tokens.",
  );
});
app.on(["GET", "HEAD"], "/login", (c) => {
  if (!c.env.ASSETS) return jsonResponse({ error: "not_found" }, 404);
  return servePrivateSpaRoute(
    c.req.raw,
    c.env.ASSETS,
    "Sign In — Agni Package Registry",
    "Sign in to manage your Agni Package Registry account.",
  );
});
app.on(["GET", "HEAD"], "/tokens", (c) => {
  if (!c.env.ASSETS) return jsonResponse({ error: "not_found" }, 404);
  return servePrivateSpaRoute(
    c.req.raw,
    c.env.ASSETS,
    "API Tokens — Agni Package Registry",
    "Manage API tokens for the Agni Package Registry.",
  );
});
app.on(["GET", "HEAD"], "/account", (c) => {
  if (!c.env.ASSETS) return jsonResponse({ error: "not_found" }, 404);
  return servePrivateSpaRoute(
    c.req.raw,
    c.env.ASSETS,
    "Account — Agni Package Registry",
    "Manage your Agni Package Registry account settings.",
  );
});
app.on(["GET", "HEAD"], "/invitations/*", (c) => {
  if (!c.env.ASSETS) return jsonResponse({ error: "not_found" }, 404);
  return servePrivateSpaRoute(
    c.req.raw,
    c.env.ASSETS,
    "Invitation — Agni Package Registry",
    "Accept or review a package ownership invitation.",
  );
});

app.get("/app.js", (c) => {
  if (c.env.ASSETS) {
    return serveSpaAsset(c.req.raw, c.env.ASSETS);
  }
  return handleAppJs();
});

async function servePackageVersionSpaRoute(
  request: Request,
  env: Env,
  rawName: string,
  rawVersion: string,
  rawTab?: string,
): Promise<Response> {
  if (rawTab !== undefined && !isPackageTab(rawTab)) {
    if (!env.ASSETS) {
      return jsonResponse(
        { error: "not_found", message: `Unknown package tab "${rawTab}"` },
        404,
      );
    }
    return serveSpaAsset(
      request,
      env.ASSETS,
      {
        title: "Tab not found — Agni Package Registry",
        description: "The requested package tab was not found in the Agni Package Registry.",
        robots: "noindex",
        initialBodyHtml: buildInitialNotFoundHtml(
          "Unknown package tab",
          `Tab "${rawTab}" is not valid for package "${rawName}".`,
          {
            href: `/packages/${encodeURIComponent(rawName)}`,
            label: `Open ${rawName}`,
          },
        ),
      },
      404,
      "no-store",
    );
  }
  if (!env.ASSETS) {
    return handleWebPackageVersion(env, rawName, rawVersion);
  }
  const validTab = rawTab !== undefined && isPackageTab(rawTab) ? rawTab : undefined;
  let validName: string;
  let validVersion: string;
  try {
    validName = validatePackageName(rawName).name;
    validVersion = validateVersionString(rawVersion);
  } catch (err) {
    if (err instanceof HttpError && err.status === 400) {
      return serveSpaAsset(
        request,
        env.ASSETS,
        {
          title: "Version not found — Agni Package Registry",
          description: "The requested package version was not found in the Agni Package Registry.",
          robots: "noindex",
          initialBodyHtml: buildInitialNotFoundHtml(
            "Package version not found",
            "The requested package name or version is invalid.",
          ),
        },
        404,
        "no-store",
      );
    }
    throw err;
  }

  const db = createDb(env.DB);
  const row = await db
    .select({
      name: packages.name,
      pkgDescription: packages.description,
      pkgRepository: packages.repository,
      pkgHomepage: packages.homepage,
      pkgLicense: packages.license,
      version: versions.version,
      yanked: versions.yanked,
      yankedReason: versions.yankedReason,
      manifestJson: versions.manifestJson,
    })
    .from(versions)
    .innerJoin(packages, eq(packages.name, versions.packageName))
    .where(and(eq(versions.packageName, validName), eq(versions.version, validVersion)))
    .get();

  if (!row) {
    return serveSpaAsset(
      request,
      env.ASSETS,
      {
        title: `${validName} ${validVersion} not found — Agni Package Registry`,
        description: `Version ${validVersion} of package ${validName} does not exist in pkg.agnilang.org.`,
        robots: "noindex",
        initialBodyHtml: buildInitialNotFoundHtml(
          "Package version not found",
          `Version ${validVersion} of package ${validName} does not exist in this registry.`,
          {
            href: `/packages/${encodeURIComponent(validName)}`,
            label: `View ${validName}`,
          },
        ),
      },
      404,
      "no-store",
    );
  }

  const [verRows, official] = await Promise.all([
    db
      .select({ version: versions.version, yanked: versions.yanked })
      .from(versions)
      .where(eq(versions.packageName, validName))
      .all(),
    isOfficialPackage(db, validName),
  ]);
  const policy = selectReleasePolicy(verRows);
  const isDefaultVersion = policy.default_version === validVersion;
  const canonicalUrl = isDefaultVersion
    ? `https://pkg.agnilang.org/packages/${encodeURIComponent(validName)}`
    : `https://pkg.agnilang.org/packages/${encodeURIComponent(validName)}/${encodeURIComponent(validVersion)}`;

  const meta = extractReleaseMetadata(row.manifestJson);
  const effectiveDesc =
    meta.description.trim().length > 0
      ? meta.description.trim().slice(0, 160)
      : row.pkgDescription.trim().length > 0
        ? row.pkgDescription.trim().slice(0, 160)
        : `Install and explore ${row.name} ${row.version} for the Agni programming language on pkg.agnilang.org.`;
  const repo = safeExternalUrl(meta.valid ? meta.repository : row.pkgRepository);
  const homepage = safeExternalUrl(meta.valid ? meta.homepage : row.pkgHomepage);
  const license = meta.valid ? meta.license : row.pkgLicense;
  const indexableTab = isIndexablePackageTab(validTab);

  return serveSpaAsset(
    request,
    env.ASSETS,
    {
      title: validTab && validTab !== "overview"
        ? `${row.name} ${row.version} — ${validTab} — Agni Package Registry`
        : `${row.name} ${row.version} — Agni Package Registry`,
      description: effectiveDesc,
      ...(indexableTab
        ? {
            canonical: canonicalUrl,
            jsonLd: {
              "@context": "https://schema.org",
              "@type": "SoftwareSourceCode",
              name: row.name,
              version: row.version,
              description: effectiveDesc,
              url: canonicalUrl,
              programmingLanguage: "Agni",
              ...(repo ? { codeRepository: repo } : {}),
              ...(license ? { license } : {}),
            },
          }
        : { robots: "noindex" }),
      initialBodyHtml: buildInitialPackageHtml({
        name: row.name,
        description: effectiveDesc,
        selectedVersion: row.version,
        license,
        repository: repo,
        homepage,
        official,
        allYanked: policy.all_yanked,
        yanked: row.yanked !== 0,
        yankedReason: row.yankedReason,
        isPinnedVersion: true,
      }),
    },
    200,
    "public, max-age=300",
  );
}

app.on(["GET", "HEAD"], "/packages/:name/:version/:tab", (c) =>
  servePackageVersionSpaRoute(
    c.req.raw,
    c.env,
    c.req.param("name"),
    c.req.param("version"),
    c.req.param("tab"),
  ),
);

app.on(["GET", "HEAD"], "/packages/:name/:version", (c) =>
  servePackageVersionSpaRoute(c.req.raw, c.env, c.req.param("name"), c.req.param("version")),
);

app.on(["GET", "HEAD"], "/packages/:name", async (c) => {
  if (c.env.ASSETS) {
    const pkgName = c.req.param("name");
    let validName: string | null = null;
    try {
      validName = validatePackageName(pkgName).name;
    } catch {
      validName = null;
    }
    if (!validName) {
      return serveSpaAsset(
        c.req.raw,
        c.env.ASSETS,
        {
          title: "Package not found — Agni Package Registry",
          description: "The requested package was not found in the Agni Package Registry.",
          robots: "noindex",
          initialBodyHtml: buildInitialNotFoundHtml(
            "Package not found",
            "The requested package name is invalid.",
          ),
        },
        404,
        "no-store",
      );
    }

    const apiBase = c.env.API_BASE_URL.replace(/\/+$/, "");
    const cache = getDefaultCache();
    const cacheKey = new Request(
      `${apiBase}/packages/${encodeURIComponent(validName)}${HTML_SEO_CACHE_QUERY}`,
      { method: "GET" },
    );
    if (cache) {
      const cached = await cache.match(cacheKey).catch(() => undefined);
      if (cached) {
        if (c.req.method === "HEAD") {
          return new Response(null, { status: cached.status, headers: cached.headers });
        }
        return cached;
      }
    }

    const db = createDb(c.env.DB);
    const row = await db
      .select({
        name: packages.name,
        description: packages.description,
        repository: packages.repository,
        homepage: packages.homepage,
        license: packages.license,
      })
      .from(packages)
      .where(eq(packages.name, validName))
      .get();

    if (!row) {
      return serveSpaAsset(
        c.req.raw,
        c.env.ASSETS,
        {
          title: `${validName} not found — Agni Package Registry`,
          description: `Package ${validName} does not exist in pkg.agnilang.org.`,
          robots: "noindex",
          initialBodyHtml: buildInitialNotFoundHtml(
            "Package not found",
            `No package named "${validName}" exists in this registry.`,
          ),
        },
        404,
        "no-store",
      );
    }

    const [verRows, official] = await Promise.all([
      db
        .select({
          version: versions.version,
          yanked: versions.yanked,
          manifestJson: versions.manifestJson,
        })
        .from(versions)
        .where(eq(versions.packageName, validName))
        .all(),
      isOfficialPackage(db, validName),
    ]);
    const policy = selectReleasePolicy(verRows);
    const selectedVer = policy.default_version
      ? verRows.find((v) => v.version === policy.default_version)
      : undefined;
    const meta = extractReleaseMetadata(selectedVer?.manifestJson);

    const rawDesc = meta.description.trim().length > 0 ? meta.description.trim() : row.description.trim();
    const description =
      rawDesc.length > 0
        ? rawDesc.slice(0, 160)
        : `Install and explore the ${row.name} package for the Agni programming language on pkg.agnilang.org.`;
    const repo = safeExternalUrl(selectedVer && meta.valid ? meta.repository : row.repository);
    const homepage = safeExternalUrl(selectedVer && meta.valid ? meta.homepage : row.homepage);
    const license = selectedVer && meta.valid ? meta.license : row.license;
    const canonical = `https://pkg.agnilang.org/packages/${encodeURIComponent(validName)}`;

    const response = await serveSpaAsset(
      c.req.raw,
      c.env.ASSETS,
      {
        title: `${row.name} — Agni Package Registry`,
        description,
        canonical,
        jsonLd: {
          "@context": "https://schema.org",
          "@type": "SoftwareSourceCode",
          name: row.name,
          ...(policy.default_version ? { version: policy.default_version } : {}),
          description,
          url: canonical,
          programmingLanguage: "Agni",
          ...(repo ? { codeRepository: repo } : {}),
          ...(license ? { license } : {}),
        },
        initialBodyHtml: buildInitialPackageHtml({
          name: row.name,
          description,
          selectedVersion: policy.default_version,
          license,
          repository: repo,
          homepage,
          official,
          allYanked: policy.all_yanked,
        }),
      },
      200,
      "public, max-age=300",
    );
    if (cache && c.req.method === "GET" && response.status === 200) {
      await cache.put(cacheKey, response.clone()).catch(() => undefined);
    }
    return response;
  }
  return handleWebPackage(c.env, c.req.param("name"));
});

app.all("*", async (c) => {
  const path = c.req.path;
  const method = c.req.method.toUpperCase();
  if (
    c.env.ASSETS &&
    (method === "GET" || method === "HEAD") &&
    !path.startsWith("/api/") &&
    !path.startsWith("/auth/")
  ) {
    if (path.startsWith("/assets/") || PUBLIC_STATIC_FILES.has(path)) {
      const assetResp = await c.env.ASSETS.fetch(c.req.raw);
      const ct = (assetResp.headers.get("content-type") ?? "").toLowerCase();
      if (assetResp.status === 404 || ct.includes("text/html")) {
        return new Response(method === "HEAD" ? null : "Not Found", {
          status: 404,
          headers: {
            "content-type": "text/plain; charset=utf-8",
            "x-content-type-options": "nosniff",
          },
        });
      }
      const headers = new Headers(assetResp.headers);
      headers.set("x-content-type-options", "nosniff");
      return new Response(method === "HEAD" ? null : assetResp.body, {
        status: assetResp.status,
        statusText: assetResp.statusText,
        headers,
      });
    }
    return serveSpaAsset(
      c.req.raw,
      c.env.ASSETS,
      {
        title: "Page not found — Agni Package Registry",
        description: "The requested page does not exist on pkg.agnilang.org.",
        robots: "noindex",
        initialBodyHtml: buildInitialNotFoundHtml(
          "Page not found",
          `No page exists at "${path}".`,
        ),
      },
      404,
      "no-store",
    );
  }
  return jsonResponse({ error: "not_found", message: `Route ${method} ${path} not found` }, 404);
});

app.onError((err) => {
  if (err instanceof HttpError) {
    return jsonResponse({ error: err.code, message: err.message }, err.status, err.headers);
  }
  if (err instanceof URIError) {
    return jsonResponse({ error: "invalid_request", message: "Malformed URL path encoding" }, 400);
  }
  console.error("unhandled_worker_error", err instanceof Error ? (err.stack ?? err.message) : String(err));
  return jsonResponse({ error: "internal_error", message: "Internal server error" }, 500);
});

export function handleRequest(request: Request, env: Env, ctx?: ExecutionContext): Promise<Response> | Response {
  return app.fetch(request, env, ctx);
}

export default {
  fetch(request: Request, env: Env, ctx: ExecutionContext): Promise<Response> | Response {
    return app.fetch(request, env, ctx);
  },
  scheduled(_controller: ScheduledController, env: Env, ctx: ExecutionContext): void {
    ctx.waitUntil(
      pruneExpiredState(createDb(env.DB)).catch((err) => {
        console.error("scheduled_prune_error", err instanceof Error ? err.message : String(err));
      }),
    );
  },
} satisfies ExportedHandler<Env>;
